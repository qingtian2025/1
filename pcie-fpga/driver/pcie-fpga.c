#if 0
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/uaccess.h>
#include <linux/slab.h>
#include <linux/interrupt.h>
#include <linux/dma-mapping.h>

// --- 配置部分：请根据实际情况修改！---
#define FPGA_VENDOR_ID  0x10ee     // Xilinx 的 Vendor ID，请替换为你的
#define FPGA_DEVICE_ID  0x9038     // 请替换为你的FPGA设备ID
#define DMA_BUFFER_SIZE (1024 * 1024) // 1MB DMA缓冲区大小

// 驱动内部结构体，用于保存设备相关资源
struct fpga_pcie_dev {
    struct pci_dev        *pdev;
    void __iomem          *bar0;          // BAR0 虚拟地址
    struct cdev           cdev;           // 字符设备结构
    struct class          *dev_class;     // 设备类
    struct device         *device;        // 设备
    int                   irq;            // 中断号
    dma_addr_t            dma_handle;     // DMA缓冲区物理地址(总线地址)
    void                  *dma_buf;       // DMA缓冲区虚拟地址(内核)
    int                   opened;
    // ... 可以添加锁、等待队列等用于同步
};

static struct class *fpga_class = NULL;
static dev_t dev_num;
static int major_num;
static int minor_num = 0;

// 函数声明
static int  fpga_pcie_probe(struct pci_dev *pdev, const struct pci_device_id *ent);
static void fpga_pcie_remove(struct pci_dev *pdev);
static int  fpga_pcie_open(struct inode *inode, struct file *filp);
static int  fpga_pcie_release(struct inode *inode, struct file *filp);
static ssize_t fpga_pcie_read(struct file *filp, char __user *buf, size_t count, loff_t *f_pos);
static ssize_t fpga_pcie_write(struct file *filp, const char __user *buf, size_t count, loff_t *f_pos);
static long  fpga_pcie_ioctl(struct file *filp, unsigned int cmd, unsigned long arg);
static irqreturn_t fpga_pcie_isr(int irq, void *dev_id);

// PCI设备ID表
static const struct pci_device_id fpga_pcie_ids[] = {
    { PCI_DEVICE(FPGA_VENDOR_ID, FPGA_DEVICE_ID) },
    { 0, }
};
MODULE_DEVICE_TABLE(pci, fpga_pcie_ids);

// PCI驱动结构体
static struct pci_driver fpga_pcie_driver = {
    .name     = "fpga_pcie",
    .id_table = fpga_pcie_ids,
    .probe    = fpga_pcie_probe,
    .remove   = fpga_pcie_remove,
};

// 文件操作结构体
static const struct file_operations fpga_pcie_fops = {
    .owner          = THIS_MODULE,
    .open           = fpga_pcie_open,
    .release        = fpga_pcie_release,
    .read           = fpga_pcie_read,
    .write          = fpga_pcie_write,
    .unlocked_ioctl = fpga_pcie_ioctl,
};

// --- 驱动核心函数实现 ---

static int fpga_pcie_probe(struct pci_dev *pdev, const struct pci_device_id *ent)
{
    struct fpga_pcie_dev *priv;
    int ret;

    printk(KERN_INFO "FPGA PCIe: Probe called\n");

    // 1. 使能PCIe设备
    ret = pcim_enable_device(pdev);
    if (ret) {
        dev_err(&pdev->dev, "Failed to enable PCI device\n");
        return ret;
    }

    // 2. 设置DMA掩码，本例设备支持32位寻址
    ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
    if (ret) {
        dev_err(&pdev->dev, "Failed to set DMA mask\n");
        return ret;
    }

    // 3. 请求并映射BAR0 (假设FPGA逻辑的配置/状态寄存器在BAR0)
    ret = pcim_iomap_regions(pdev, BIT(0), "fpga_pcie");
    if (ret) {
        dev_err(&pdev->dev, "Failed to request/iomap BAR0\n");
        return ret;
    }
    // 申请并初始化私有数据结构
    priv = devm_kzalloc(&pdev->dev, sizeof(*priv), GFP_KERNEL);
    if (!priv) {
        dev_err(&pdev->dev, "Failed to allocate private data\n");
        return -ENOMEM;
    }
    priv->pdev = pdev;
    priv->bar0 = pcim_iomap_table(pdev)[0]; // 获取映射后的BAR0虚拟地址
    pci_set_drvdata(pdev, priv);
    dev_info(&pdev->dev, "BAR0 mapped at %p\n", priv->bar0);

    // 4. 开启总线主控能力，以便进行DMA传输
    pci_set_master(pdev);

    // 5. 分配DMA缓冲区
    priv->dma_buf = dma_alloc_coherent(&pdev->dev, DMA_BUFFER_SIZE, &priv->dma_handle, GFP_KERNEL);
    if (!priv->dma_buf) {
        dev_err(&pdev->dev, "Failed to allocate DMA buffer\n");
        return -ENOMEM;
    }
    dev_info(&pdev->dev, "DMA buffer allocated: vaddr=%p, dma_addr=%pad\n", priv->dma_buf, &priv->dma_handle);

    // 6. 申请中断 (本例为MSI-X，可根据FPGA设计调整)
    ret = pci_alloc_irq_vectors(pdev, 1, 1, PCI_IRQ_MSI | PCI_IRQ_MSIX);
    if (ret < 0) {
        dev_err(&pdev->dev, "Failed to allocate MSI/MSI-X vectors\n");
        return ret;
    }
    priv->irq = pci_irq_vector(pdev, 0);
    ret = request_irq(priv->irq, fpga_pcie_isr, 0, "fpga_pcie", priv);
    if (ret) {
        dev_err(&pdev->dev, "Failed to register IRQ handler\n");
        return ret;
    }
    dev_info(&pdev->dev, "IRQ %u allocated\n", priv->irq);

    // 7. 创建字符设备 (/dev/fpga_pcie)
    if (major_num == 0) {
        // 动态分配设备号
        ret = alloc_chrdev_region(&dev_num, 0, 1, "fpga_pcie");
        if (ret < 0) {
            dev_err(&pdev->dev, "Failed to allocate device number\n");
            return ret;
        }
        major_num = MAJOR(dev_num);
        minor_num = MINOR(dev_num);
    } else {
        dev_num = MKDEV(major_num, minor_num);
        ret = register_chrdev_region(dev_num, 1, "fpga_pcie");
        if (ret < 0) {
            dev_err(&pdev->dev, "Failed to register device number\n");
            return ret;
        }
    }

    cdev_init(&priv->cdev, &fpga_pcie_fops);
    priv->cdev.owner = THIS_MODULE;
    ret = cdev_add(&priv->cdev, dev_num, 1);
    if (ret) {
        dev_err(&pdev->dev, "Failed to add cdev\n");
        unregister_chrdev_region(dev_num, 1);
        return ret;
    }

    // 创建设备类并在/sys/class下创建条目
    if (fpga_class == NULL) {
        fpga_class = class_create(THIS_MODULE, "fpga_class");
        if (IS_ERR(fpga_class)) {
            dev_err(&pdev->dev, "Failed to create class\n");
            cdev_del(&priv->cdev);
            unregister_chrdev_region(dev_num, 1);
            return PTR_ERR(fpga_class);
        }
    }
    priv->device = device_create(fpga_class, NULL, dev_num, NULL, "fpga_pcie");
    if (IS_ERR(priv->device)) {
        dev_err(&pdev->dev, "Failed to create device\n");
        class_destroy(fpga_class);
        cdev_del(&priv->cdev);
        unregister_chrdev_region(dev_num, 1);
        return PTR_ERR(priv->device);
    }

    dev_info(&pdev->dev, "FPGA PCIe driver probed successfully\n");
    return 0;
}

static void fpga_pcie_remove(struct pci_dev *pdev)
{
    struct fpga_pcie_dev *priv = pci_get_drvdata(pdev);
    if (!priv) return;

    device_destroy(fpga_class, dev_num);
    cdev_del(&priv->cdev);
    unregister_chrdev_region(dev_num, 1);
    if (fpga_class) {
        class_destroy(fpga_class);
        fpga_class = NULL;
    }

    // 释放中断
    if (priv->irq) {
        free_irq(priv->irq, priv);
    }
    pci_free_irq_vectors(pdev);

    // 释放DMA缓冲区
    if (priv->dma_buf) {
        dma_free_coherent(&pdev->dev, DMA_BUFFER_SIZE, priv->dma_buf, priv->dma_handle);
    }

    pci_disable_device(pdev);
    dev_info(&pdev->dev, "FPGA PCIe driver removed\n");
}

static int fpga_pcie_open(struct inode *inode, struct file *filp)
{
    struct fpga_pcie_dev *priv = container_of(inode->i_cdev, struct fpga_pcie_dev, cdev);
    filp->private_data = priv;
    if (priv->opened) {
        return -EBUSY;
    }
    priv->opened = 1;
    printk(KERN_INFO "FPGA PCIe device opened\n");
    return 0;
}

static int fpga_pcie_release(struct inode *inode, struct file *filp)
{
    struct fpga_pcie_dev *priv = filp->private_data;
    priv->opened = 0;
    printk(KERN_INFO "FPGA PCIe device closed\n");
    return 0;
}

static ssize_t fpga_pcie_read(struct file *filp, char __user *buf, size_t count, loff_t *f_pos)
{
    struct fpga_pcie_dev *priv = filp->private_data;
    size_t max_read = DMA_BUFFER_SIZE - *f_pos;
    if (count > max_read) count = max_read;
    if (count == 0) return 0;

    // 将DMA缓冲区的数据拷贝到用户空间
    if (copy_to_user(buf, priv->dma_buf + *f_pos, count)) {
        return -EFAULT;
    }
    *f_pos += count;
    return count;
}

static ssize_t fpga_pcie_write(struct file *filp, const char __user *buf, size_t count, loff_t *f_pos)
{
    struct fpga_pcie_dev *priv = filp->private_data;
    size_t max_write = DMA_BUFFER_SIZE - *f_pos;
    if (count > max_write) count = max_write;
    if (count == 0) return 0;

    // 将用户空间数据拷贝到DMA缓冲区
    if (copy_from_user(priv->dma_buf + *f_pos, buf, count)) {
        return -EFAULT;
    }
    *f_pos += count;
    return count;
}

static long fpga_pcie_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
    struct fpga_pcie_dev *priv = filp->private_data;
    switch (cmd) {
        case 0:
            // 示例命令：打印DMA缓冲区物理地址
            printk(KERN_INFO "DMA buffer phys addr: %pad\n", &priv->dma_handle);
            break;
        // 可以添加更多自定义命令
        default:
            return -EINVAL;
    }
    return 0;
}

// 中断处理函数
static irqreturn_t fpga_pcie_isr(int irq, void *dev_id)
{
    struct fpga_pcie_dev *priv = dev_id;
    // 读取FPGA中断状态寄存器 (假设偏移量为0x10)
    u32 status = ioread32(priv->bar0 + 0x10);
    if (status & 0x1) {
        // 处理DMA完成中断
        printk(KERN_INFO "FPGA PCIe: DMA done interrupt received\n");
        // 清除中断标志 (向FPGA写1清0，具体取决于设计)
        iowrite32(0x1, priv->bar0 + 0x10);
        return IRQ_HANDLED;
    }
    return IRQ_NONE;
}

// 模块加载入口
static int __init fpga_pcie_init(void)
{
    printk(KERN_INFO "FPGA PCIe driver loaded\n");
    return pci_register_driver(&fpga_pcie_driver);
}

// 模块卸载出口
static void __exit fpga_pcie_exit(void)
{
    pci_unregister_driver(&fpga_pcie_driver);
    printk(KERN_INFO "FPGA PCIe driver unloaded\n");
}

module_init(fpga_pcie_init);
module_exit(fpga_pcie_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Your Name");
MODULE_DESCRIPTION("FPGA PCIe driver for custom FPGA logic");
MODULE_VERSION("1.0");
#else
// SPDX-License-Identifier: GPL-2.0-only
/*
 * FPGA I2C MUX driver for CH341F -> FPGA -> 10x ES8311
 *
 * Hardware: FPGA implements a register-controlled I2C switch (1-to-10).
 *   - Physical I2C bus comes from CH341F (USB-I2C).
 *   - FPGA is a PCIe device with a BAR containing a channel select register.
 *   - Writing 0..9 to that register selects which downstream ES8311 is connected.
 *
 * This driver:
 *   1. Probes PCIe device, maps BAR.
 *   2. Retrieves parent I2C adapter (assumed to be i2c-0, from CH341F).
 *   3. Creates an i2c-mux with 10 channels.
 *   4. For each channel, registers an ES8311 device (addr 0x18).
 *
 * Build: make -C /lib/modules/$(uname -r)/build M=$(PWD) modules
 */

#include <linux/module.h>
#include <linux/pci.h>
#include <linux/i2c.h>
#include <linux/i2c-mux.h>
#include <linux/delay.h>

/* FPGA register offset (within BAR0) for channel selection */
#define MUX_SELECT_REG_OFFSET   0x00

/* Number of downstream channels (ES8311 count) */
#define NUM_CHANNELS            10

/* ES8311 I2C address (typical, check your hardware) */
#define ES8311_I2C_ADDR         0x18

/* Parent I2C bus number (where CH341F appears).
 * In a real system you might pass this via module parameter.
 * Here we assume it's bus 0. */
#define PARENT_I2C_BUS_NR       0

struct fpga_mux_dev {
    struct pci_dev *pdev;
    void __iomem *bar0;                /* mapped BAR0 */
    struct i2c_adapter *parent_adap;   /* physical I2C adapter (CH341F) */
    struct i2c_mux_core *muxc;         /* i2c-mux core */
};

/* Called by i2c-mux framework before any transaction on a given channel.
 * Write the channel number to FPGA register to physically connect the bus.
 */
static int fpga_mux_select(struct i2c_mux_core *muxc, u32 chan)
{
    struct fpga_mux_dev *fpga = i2c_mux_priv(muxc);

    if (chan >= NUM_CHANNELS)
        return -EINVAL;

    writeb((u8)chan, fpga->bar0 + MUX_SELECT_REG_OFFSET);
    /* Optional: small delay to let FPGA settle (if needed) */
    udelay(10);

    dev_dbg(&fpga->pdev->dev, "selected channel %u\n", chan);
    return 0;
}

/* Optional deselect – not strictly needed, but can be used to disconnect
 * all channels after transaction. Here we do nothing.
 */
static int fpga_mux_deselect(struct i2c_mux_core *muxc, u32 chan)
{
    /* Some hardware may want to write an invalid value (e.g. 0xFF) */
    return 0;
}

/* Probe function for PCIe device */
static int fpga_mux_pcie_probe(struct pci_dev *pdev,
                               const struct pci_device_id *id)
{
    struct fpga_mux_dev *fpga;
    int ret, i;

    fpga = devm_kzalloc(&pdev->dev, sizeof(*fpga), GFP_KERNEL);
    if (!fpga)
        return -ENOMEM;
    fpga->pdev = pdev;
    pci_set_drvdata(pdev, fpga);

    /* Enable PCIe device */
    ret = pcim_enable_device(pdev);
    if (ret) {
        dev_err(&pdev->dev, "pcim_enable_device failed: %d\n", ret);
        return ret;
    }
    pci_set_master(pdev);

    /* Request and map BAR0 (assume channel select register lives there) */
    ret = pcim_iomap_regions(pdev, BIT(0), "fpga_i2c_mux");
    if (ret) {
        dev_err(&pdev->dev, "pcim_iomap_regions failed: %d\n", ret);
        return ret;
    }
    fpga->bar0 = pcim_iomap_table(pdev)[0];

    /* Get parent I2C adapter (physical bus from CH341F) */
    fpga->parent_adap = i2c_get_adapter(PARENT_I2C_BUS_NR);
    if (!fpga->parent_adap) {
        dev_err(&pdev->dev, "Cannot get parent I2C adapter (bus %d)\n",
                PARENT_I2C_BUS_NR);
        return -ENODEV;
    }

    /* Allocate i2c-mux core */
    fpga->muxc = i2c_mux_alloc(fpga->parent_adap, &pdev->dev,
                               NUM_CHANNELS, 0, 0,
                               fpga_mux_select, fpga_mux_deselect);
    if (!fpga->muxc) {
        ret = -ENOMEM;
        goto err_put_adapter;
    }
    fpga->muxc->priv = fpga;

    /* Add each channel as a new I2C adapter */
    for (i = 0; i < NUM_CHANNELS; i++) {
        ret = i2c_mux_add_adapter(fpga->muxc, 0, i, 0);
        if (ret) {
            dev_err(&pdev->dev, "Failed to add mux channel %d\n", i);
            goto err_del_adapters;
        }
        dev_info(&pdev->dev, "Added I2C mux channel %d as bus %d\n",
                 i, fpga->muxc->adapter[i]->nr);
    }

    /* Now register an ES8311 device on each virtual adapter */
    for (i = 0; i < NUM_CHANNELS; i++) {
        struct i2c_adapter *adap = fpga->muxc->adapter[i];
        struct i2c_board_info info = {
            I2C_BOARD_INFO("es8311", ES8311_I2C_ADDR),
        };
        struct i2c_client *client;

        client = i2c_new_client_device(adap, &info);
        if (IS_ERR(client)) {
            dev_err(&pdev->dev,
                    "Failed to register ES8311 on channel %d (bus %d)\n",
                    i, adap->nr);
            /* Continue anyway, not fatal */
        } else {
            dev_info(&pdev->dev,
                     "Registered ES8311 on channel %d (i2c-%d, addr 0x%02x)\n",
                     i, adap->nr, ES8311_I2C_ADDR);
        }
    }

    return 0;

err_del_adapters:
    i2c_mux_del_adapters(fpga->muxc);
err_put_adapter:
    i2c_put_adapter(fpga->parent_adap);
    return ret;
}

/* Remove function */
static void fpga_mux_pcie_remove(struct pci_dev *pdev)
{
    struct fpga_mux_dev *fpga = pci_get_drvdata(pdev);

    if (fpga->muxc) {
        i2c_mux_del_adapters(fpga->muxc);
        i2c_put_adapter(fpga->parent_adap);
    }

    /* PCI resources are automatically freed by pcim_* */
    dev_info(&pdev->dev, "FPGA I2C mux driver removed\n");
}

/* PCI device ID table – replace with your actual FPGA VID/PID */
static const struct pci_device_id fpga_mux_ids[] = {
    { PCI_DEVICE(0x1A86, 0xFFFF) },   /* Placeholder: 0x1A86 is WCH, 0xFFFF is dummy */
    { }
};
MODULE_DEVICE_TABLE(pci, fpga_mux_ids);

static struct pci_driver fpga_mux_driver = {
    .name     = "fpga_i2c_mux",
    .id_table = fpga_mux_ids,
    .probe    = fpga_mux_pcie_probe,
    .remove   = fpga_mux_pcie_remove,
};
module_pci_driver(fpga_mux_driver);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Your Name <your.email@example.com>");
MODULE_DESCRIPTION("FPGA I2C MUX (1-to-10) driver for ES8311 audio codecs");
#endif
