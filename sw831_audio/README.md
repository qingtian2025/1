 *
 * 加载驱动后，测试
 *
 * 1. 使用 lsmod 确认模块已加载
 *  lsmod | grep sw831_audio
 *  insmod sw831_audio.ko
 *  rmmod sw831_audio.ko
 * 2. 检查 ALSA 声卡设备
 *  cat /proc/asound/cards
 *  aplay -l
 *  arecord -l
 *  ls -l /dev/snd/
 * 3. 使用 ls -l /sys/bus/pci/devices/0001:0c:00.0/
 *  查看 创建的 sysfs 文件
 *  cat /sys/bus/pci/devices/0001:0c:00.0/fpga_ver_num
 *  cat /sys/bus/pci/devices/0001:0c:00.0/fpga_ver_date
 *  echo <通道号> > /sys/bus/pci/devices/0001:0c:00.0/es8311_channel
 *  cat /sys/bus/pci/devices/0001:0c:00.0/es8311_id
 *  cat /sys/bus/pci/devices/0001:0c:00.0/dma_phys
 * 4. 使用 amixer -c 7 controls 查看新增控件。log:sw831_audio 0001:0c:00.0: Card number: 7
 *  示例命令：
 *  # 设置通道 0 播放音量为 0dB
 *  amixer -c 7 sset 'Ch0 Playback Volume' 191
 *  # 设置通道 5 的 ADC PGA 增益为 12dB (值 4)
 *  amixer -c 7 sset 'Ch5 ADC PGA Gain' 4
 *  # 启用通道 5 的 ALC，并设置窗口大小为 16
 *  amixer -c 7 sset 'Ch5 ALC Enable' on
 *  amixer -c 7 sset 'Ch5 ALC Window Size' 16
 *  # 启用通道 0 的 DRC
 *  amixer -c 7 sset 'Ch0 DRC Enable' on
 *
 * 5. 测试/dev/sw831_dma
 *  # 测试 H2C（主机 -> FPGA）
 *  # 写入 256 字节 0 到 255 的递增字节序列（共 256 字节）
 *  python3 -c "import sys; sys.stdout.buffer.write(bytes(range(256)))" > /tmp/seq.bin
 *  dd if=/tmp/seq.bin of=/dev/sw831_dma bs=256 count=1
 *  cat /proc/interrupts | grep sw831_audio 中断计数+1
 *  # 将 /tmp/seq.bin递增字节序列，转换为 16 位 WAV
 *  sox -r 48000 -e unsigned -b 8 -c 1 /tmp/seq.bin -e signed -b 16 /tmp/seq.wav
 *  sox -t raw -r 48000 -e unsigned -b 8 -c 1 /tmp/seq.bin -t wav -e signed -b 16 /tmp/seq.wav
 *  # 测试 C2H（FPGA -> 主机）
 *  # FPGA 内部产生递增字节序列
 *  dd if=/dev/sw831_dma of=/tmp/c2h_test.bin bs=256 count=1
 *  hexdump -C /tmp/c2h_test.bin
 *  hexdump -C -n 256 /tmp/c2h_test.bin
 *  # 读取 256 字节并转为十六进制 若预期是 00 01 02 ... FF，则输出应为：
 *  # 00 01 02 03 ... FE FF
 *  cat /proc/interrupts | grep sw831_audio 中断计数+1
 *
 * 6. 播放 & 录音联合测试
 *  # 播放测试 (Playback)
 *  aplay -D hw:7,0 test.wav    通道 0
 *      -D hw:7,0：指定声卡 7 的设备 0（通道 0，播放）。
 *      test.wav：必须为 PCM WAV 文件，采样率、位深、声道数需与设备支持匹配（当前驱动仅支持单声道 16bit LE 44.1/48kHz）。
 *  aplay -D hw:7,0 /tmp/seq.wav    通道 0
 *  # 录音测试 (Capture)
 *  arecord -D hw:7,5 -f S16_LE -r 48000 -c 1 -d 1 /tmp/rec.wav
 *      -D hw:7,5：声卡 7 的设备 5（通道 5，录音）。 -f S16_LE：16位有符号小端格式。 -r 48000：采样率 48kHz。 -c 1：单声道。 -d 1：录制 1 秒
 *      ls -lh /tmp/rec.wav      # 应约 96KB (48000*2 字节/秒) hexdump -C -n 256 /tmp/rec.wav     # 查看前256字节，WAV头后应有非零数据
 *  # 播放 & 录音联合测试（环回）
 *  # 生成 1 秒 1kHz 正弦波 WAV
 *  sox -n -r 48000 -b 16 -c 1 test.wav synth 1 sine 1000
 *  # 后台录音 1 秒，同时播放
 *  arecord -D hw:7,5 -f S16_LE -r 48000 -c 1 -d 1 /tmp/loopback.wav &
 *  aplay -D hw:7,0 test.wav
 *  wait
 *  # 比较原始和录音文件（忽略静音头部）
 *  sox test.wav /tmp/loopback.wav --plot -n remix 1 2>&1 | grep -v "In:"
 *
 
 
 
 
log:
[ 1334.360000] sw831_audio 0001:0c:00.0: enabling device (0400 -> 0402)
[ 1334.360000] sw831_audio 0001:0c:00.0: BAR0 mapped at 0xfff08900e0900000 (phys: 0x8900e0900000)
[ 1334.370000] sw831_audio 0001:0c:00.0: FPGA Ver: 0x26041401, Family: 0x05a
[ 1334.370000] sw831_audio 0001:0c:00.0: Card number: 7
[ 1334.370000] sw831_audio 0001:0c:00.0: PCM device 0: number 0
[ 1334.370000] sw831_audio 0001:0c:00.0: PCM device 1: number 1
[ 1334.370000] sw831_audio 0001:0c:00.0: PCM device 2: number 2
[ 1334.370000] sw831_audio 0001:0c:00.0: PCM device 3: number 3
[ 1334.370000] sw831_audio 0001:0c:00.0: PCM device 4: number 4
[ 1334.370000] sw831_audio 0001:0c:00.0: PCM device 5: number 5
[ 1334.370000] sw831_audio 0001:0c:00.0: PCM device 6: number 6
[ 1334.370000] sw831_audio 0001:0c:00.0: PCM device 7: number 7
[ 1334.370000] sw831_audio 0001:0c:00.0: PCM device 8: number 8
[ 1334.370000] sw831_audio 0001:0c:00.0: PCM device 9: number 9
[ 1334.370000] sw831_audio 0001:0c:00.0: Found I2C adapter: ch34x-mphsi-i2c at bus 001 device 011
[ 1334.370000] sw831_audio 0001:0c:00.0: Found SPI device spi0.0
[ 1334.370000] SPI read RX: 
[ 1334.370000] 0x00 
[ 1334.370000] 0x11 
[ 1334.370000] sw831_audio 0001:0c:00.0: FPGA version num: 1.1
[ 1334.380000] SPI read RX: 
[ 1334.380000] 0x00 
[ 1334.380000] 0x10 
[ 1334.380000] sw831_audio 0001:0c:00.0: Invalid date: 2020-00-16
[ 1334.380000] sw831_audio 0001:0c:00.0: FPGA build date: 2020-00-16
[ 1334.380000] es8311 id: 0x83 0x11 
[ 1334.380000] sw831_audio 0001:0c:00.0: ES8311 detected on channel 0
[ 1334.460000] es8311 id: 0x83 0x11 
[ 1334.460000] sw831_audio 0001:0c:00.0: ES8311 detected on channel 1
[ 1334.500000] sw831_audio 0001:0c:00.0: Open PCM device 0 for channel 0, dma_area=0xfff00000c1200000, dma_addr=0xc1200000
[ 1334.500000] sw831_audio 0001:0c:00.0: Open PCM device 0 for channel 0, dma_area=0xfff00000c1200000, dma_addr=0xc1200000
[ 1334.500000] sw831_audio 0001:0c:00.0: Open PCM device 0 for channel 0, dma_area=0xfff00000c1200000, dma_addr=0xc1200000
[ 1334.500000] sw831_audio 0001:0c:00.0: Open PCM device 0 for channel 0, dma_area=0xfff00000c1200000, dma_addr=0xc1200000
[ 1334.500000] sw831_audio 0001:0c:00.0: Open PCM device 0 for channel 0, dma_area=0xfff00000c1200000, dma_addr=0xc1200000
[ 1334.520000] sw831_audio 0001:0c:00.0: Open PCM device 0 for channel 0, dma_area=0xfff00000c1200000, dma_addr=0xc1200000
[ 1334.530000] sw831_audio 0001:0c:00.0: Open PCM device 0 for channel 0, dma_area=0xfff00000c1200000, dma_addr=0xc1200000
[ 1334.560000] es8311 id: 0x83 0x11 
[ 1334.560000] sw831_audio 0001:0c:00.0: ES8311 detected on channel 2
[ 1334.580000] sw831_audio 0001:0c:00.0: DMA start: ch0, direction=playback, phys=0xc1200000, len=176400
[ 1334.640000] es8311 id: 0xFF 0xFF 
[ 1334.640000] sw831_audio 0001:0c:00.0: Wrong ID on channel 3: 0xffff
[ 1334.640000] es8311 id: 0x83 0x11 
[ 1334.640000] sw831_audio 0001:0c:00.0: ES8311 detected on channel 4
[ 1334.720000] es8311 id: 0x83 0x11 
[ 1334.720000] sw831_audio 0001:0c:00.0: ES8311 detected on channel 5
[ 1334.800000] es8311 id: 0x83 0x11 
[ 1334.800000] sw831_audio 0001:0c:00.0: ES8311 detected on channel 6
[ 1334.880000] es8311 id: 0x83 0x11 
[ 1334.880000] sw831_audio 0001:0c:00.0: ES8311 detected on channel 7
[ 1334.960000] es8311 id: 0x83 0x11 
[ 1334.960000] sw831_audio 0001:0c:00.0: ES8311 detected on channel 8
[ 1335.040000] es8311 id: 0x83 0x11 
[ 1335.040000] sw831_audio 0001:0c:00.0: ES8311 detected on channel 9
[ 1335.120000] sw831_audio 0001:0c:00.0: Initialized 9/10 ES8311 channels
[ 1335.120000] sw831_audio 0001:0c:00.0: Gain interrupt mode enabled
[ 1335.120000] sw831_audio 0001:0c:00.0: Created char device /dev/sw831_dma for DMA test
[ 1339.590000] sw831_audio 0001:0c:00.0: DMA start: ch0, direction=playback, phys=0xc1200000, len=176400
[ 1553.480000] SPI read RX: 
[ 1553.480000] 0x00 
[ 1553.480000] 0x10 
[ 1553.480000] sw831_audio 0001:0c:00.0: Invalid date: 2020-00-16
[ 1629.290000] SPI read RX: 
[ 1629.290000] 0x00 
[ 1629.290000] 0x10 
[ 1629.290000] sw831_audio 0001:0c:00.0: Invalid date: 2020-00-16
[ 1888.080000] SPI read RX: 
[ 1888.080000] 0x00 
[ 1888.080000] 0x10 
[ 1888.080000] sw831_audio 0001:0c:00.0: Invalid date: 2020-00-16
[ 2055.620000] sw831_audio 0001:0c:00.0: H2C DMA write: 256 bytes requested
[ 2055.620000] sw831_audio 0001:0c:00.0: H2C DMA: phys_addr=0xc1200000, len=256
[ 2055.620000] sw831_audio 0001:0c:00.0: H2C DMA: start pulse sent
[ 2055.620000] sw831_audio 0001:0c:00.0: H2C DMA: completed, irq_count=1
[ 2981.070000] sw831_audio 0001:0c:00.0: H2C DMA write: 256 bytes requested
[ 2981.070000] sw831_audio 0001:0c:00.0: H2C DMA: phys_addr=0xc1200000, len=256
[ 2981.070000] sw831_audio 0001:0c:00.0: H2C DMA: start pulse sent
[ 2981.070000] sw831_audio 0001:0c:00.0: H2C DMA: completed, irq_count=2
[ 2991.820000] sw831_audio 0001:0c:00.0: H2C DMA write: 256 bytes requested
[ 2991.820000] sw831_audio 0001:0c:00.0: H2C DMA: phys_addr=0xc1200000, len=256
[ 2991.820000] sw831_audio 0001:0c:00.0: H2C DMA: start pulse sent
[ 2991.820000] sw831_audio 0001:0c:00.0: H2C DMA: completed, irq_count=3
[49543.830000] sw831_audio 0001:0c:00.0: C2H DMA read: 256 bytes requested
[49543.830000] sw831_audio 0001:0c:00.0: C2H DMA: start pulse sent
[49543.950000] sw831_audio 0001:0c:00.0: C2H DMA: after wait, irq_count=5
[49543.950000] sw831_audio 0001:0c:00.0: C2H DMA: 256 bytes returned to user



