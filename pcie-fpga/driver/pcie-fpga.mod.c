#include <linux/build-salt.h>
#include <linux/module.h>
#include <linux/vermagic.h>
#include <linux/compiler.h>

BUILD_SALT;

MODULE_INFO(vermagic, VERMAGIC_STRING);
MODULE_INFO(name, KBUILD_MODNAME);

__visible struct module __this_module
__section(.gnu.linkonce.this_module) = {
	.name = KBUILD_MODNAME,
	.init = init_module,
#ifdef CONFIG_MODULE_UNLOAD
	.exit = cleanup_module,
#endif
	.arch = MODULE_ARCH_INIT,
};

#ifdef CONFIG_RETPOLINE
MODULE_INFO(retpoline, "Y");
#endif

static const struct modversion_info ____versions[]
__used __section(__versions) = {
	{ 0x447dc444, "module_layout" },
	{ 0xfa53f7fd, "pci_unregister_driver" },
	{ 0x675b9981, "__pci_register_driver" },
	{ 0xfb578fc5, "memset" },
	{ 0x9e911a28, "device_create" },
	{ 0xb499130b, "__class_create" },
	{ 0x5c4293de, "cdev_add" },
	{ 0x1350c3e5, "cdev_init" },
	{ 0x3fd78f3b, "register_chrdev_region" },
	{ 0xe3ec2f2b, "alloc_chrdev_region" },
	{ 0x2072ee9b, "request_threaded_irq" },
	{ 0xce785c12, "pci_irq_vector" },
	{ 0x55e618d0, "pci_alloc_irq_vectors_affinity" },
	{ 0x7da62e38, "dma_alloc_attrs" },
	{ 0xf861c3bc, "pci_set_master" },
	{ 0xb214984e, "pcim_iomap_table" },
	{ 0x36fa7e35, "devm_kmalloc" },
	{ 0x8d63d85f, "pcim_iomap_regions" },
	{ 0x8ef0d842, "dma_set_coherent_mask" },
	{ 0x3bac6af5, "dma_set_mask" },
	{ 0x85fd3550, "_dev_err" },
	{ 0x745b809b, "pcim_enable_device" },
	{ 0x4a453f53, "iowrite32" },
	{ 0xe484e35f, "ioread32" },
	{ 0x2cfde9a2, "warn_slowpath_fmt" },
	{ 0xa792eccc, "__copy_user" },
	{ 0xc1514a3b, "free_irq" },
	{ 0xb756eec0, "_dev_info" },
	{ 0xef608fdf, "pci_disable_device" },
	{ 0xf9e12e28, "dma_free_attrs" },
	{ 0xbdbb155, "pci_free_irq_vectors" },
	{ 0xc78150be, "class_destroy" },
	{ 0x6091b333, "unregister_chrdev_region" },
	{ 0xa1a29740, "cdev_del" },
	{ 0x9a03608a, "device_destroy" },
	{ 0xc5850110, "printk" },
};

MODULE_INFO(depends, "");

MODULE_ALIAS("pci:v000010EEd00009038sv*sd*bc*sc*i*");

MODULE_INFO(srcversion, "4F05E52016E0E5919FE3812");
