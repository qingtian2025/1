scp cmd:
nrg100@nrg100-pc:~/sw831/sw831_audio/demo$ scp spi_i2c_test jc@192.168.100.132:/home/jc/driver/sw831_audio/demo/
Kylin V10 SP1
jc@192.168.100.132's password:
spi_i2c_test                                                                                                                                                100%   22KB   4.4MB/s   00:00
nrg100@nrg100-pc:~/sw831/sw831_audio/demo$

V520 rk3568 车通项目 I型盒 指挥型中断,8311 code station:
file:///media/nrg100/本地磁盘D/22_output/rk356x_linux_5.10_20221021/rk356x_linux_5.10_20221021/kernel/sound/soc/codecs es8311.c es8311.h
file:///media/nrg100/本地磁盘D/22_output/rk356x_linux_5.10_20221021/rk356x_linux_5.10_20221021/kernel/Documentation/devicetree/bindings/sound es8311.txt
file:///media/nrg100/本地磁盘D/22_output/rk356x_linux_5.10_20221021/rk356x_linux_5.10_20221021/kernel/arch/arm/boot/dts 

i2c read 0xFD:
001100000111111010
001100010100000111
0011 0000 0 1111 1101 0
0011 0001 0 1000 0011 1

IP&user&pssward:
工位电脑192.168.100.79/192.168.60.59
虚拟机loongson@192.168.252.128
降噪网关：ssh jc@192.168.100.136 Justcome@123
降噪网关编译环境nrg100@192.168.100.86 1
虚拟声卡ssh kylin@192.168.100.51 jiaxun.123
scp spi_i2c_test jc@192.168.100.132:/home/jc/driver/sw831_audio/demo/
