# OV5640 单帧采集与 SD 卡保存调试报告

日期：2026-12-08  
硬件：MicroPhase Z7-Lite Z7010（xc7z010clg400-1）+ 单路 OV5640 20-pin 摄像头  
软件：Vivado / Vitis 2023.2，Vitis standalone PS 应用，FatFs

## 目标与结果

实现上电运行一次拍照：PS 通过 EMIO SCCB 配置 OV5640；PL 侧视频采集链路通过 AXI VDMA 将一帧写入 DDR；PS 使缓存与 DMA 数据同步后，将帧写成 FAT32 SD 卡根目录下的 `capture.bmp`。

本次已在板上成功完成采集和写卡。串口最终输出了 `[OK] saved 0:/capture.bmp (2359350 bytes, 1024x768 BMP)` 和 `[DONE]`。提供的 `E:\CAPTURE.BMP` 文件头核验为 BMP（`BM`），1024×768、24 位，实际与声明长度均为 2,359,350 字节；像素数据为 2,359,296 字节，另有 54 字节 BMP 头。

## 工程组成与运行方式

- Vivado 工程：`camera_test.xpr`；目标器件 `xc7z010clg400-1`。
- 实际 Vitis workspace：`camera_test_vitis_xsa2`；运行应用：`camera_test`。
- 应用入口：`camera_test_vitis_xsa2/camera_test/src/main.c`。
- 关键软件模块：`src/ov5640`（传感器寄存器配置）、`src/emio_sccb_cfg`（EMIO SCCB）、`src/vdma_api`（VDMA 帧缓存配置）。
- 当前启动方式为 JTAG：Vivado 下载 bitstream 配置 PL，Vitis 把 ELF 下载到 PS 的 ARM Cortex-A9 并运行。SD 卡在本次测试中仅保存 BMP，不负责启动系统。
- SD 卡需为 FatFs 可识别的 FAT32；目标路径为 `0:/capture.bmp`。每次运行会重新创建并覆盖该文件。
- 终端使用 COM9、115200 baud、8 数据位、无校验、1 停止位。PS UART0 映射到 `0xE0000000`。

## 调试过程

### 1. 先确认工具链和硬件产物

Vitis Unified IDE 拒绝复用 Classic IDE 的 workspace，因此使用 Vitis Classic workspace 单独打开工程。Vivado 中需要完成综合、实现和 bitstream 生成，再导出硬件平台供 Vitis 使用。调试中途曾遇到 `Spawn failed`，通过在 Vivado 中完成综合与实现后继续，最终成功生成 bitstream、导出 XSA 并建立 Vitis 平台与应用。

### 2. 先让 UART 报状态

最初 ELF 下载并运行后，串口没有输出。程序增加了 UART0 初始化、阶段标记和带错误编号的诊断输出后，使用 COM9/115200 才能逐步看到启动、SD、相机和 VDMA 状态。之后不再只凭“终端空白”判断程序是否运行，而是分阶段确认执行到了哪里。

### 3. 确认相机控制链路

程序通过 EMIO SCCB 读取 OV5640 芯片 ID `0x5640`，与预期值一致；随后按 1024×768 模式写入传感器配置。这个检查把排线、接口、EMIO SCCB 和传感器应答放在同一条验证链路中，确认问题已经进入视频采集阶段，而不是相机完全未连接。

摄像头输出被安排在 VDMA S2MM 已经 armed 之后再开启，避免 DMA 尚未准备好时传感器已开始输出而丢失首帧。

### 4. 分析 VDMA 状态，而不是见错误就退出

早期日志报 S2MM error interrupt `pending=0x00004000`。寄存器还曾出现不合理的尺寸/stride 值；后续诊断直接打印 S2MM 控制、状态、VSIZE、HSIZE、stride 和起始地址，便于对照配置。稳定配置下，期望几何为：

- `HSIZE = 1024 × 3 = 3072` 字节/行
- `STRIDE = 3072` 字节
- `VSIZE = 768` 行
- 一帧 DDR 数据 = `3072 × 768 = 2,359,296` 字节

进一步的错误状态显示 line/frame-size mismatch 标志，但未见 AXI slave/decode 故障；帧计数中断也同时出现过。将仅由启动阶段尺寸不完整触发的 size mismatch 记录为可恢复告警，跳过启动中的不完整帧，再等待完整帧；总线访问、地址译码等硬错误仍按失败处理。成功运行时先出现一次可恢复告警，随后收到帧计数完成事件并停止 S2MM。

AMD AXI VDMA PG020 的 [Hardware Debug](https://docs.amd.com/r/en-US/pg020_axi_vdma/Hardware-Debug) 说明，启动时传入部分帧会导致常见帧尺寸错误，通道不会因此停止，错误状态需要显式清除后再判断是否持续。本程序清除错误中断，只容忍一次行/帧尺寸告警；如果出现 AXI slave/decode 故障、无关 internal error 或重复尺寸错误，就按失败处理，并要求之后收到帧计数完成事件才继续。

### 5. 处理 DDR 缓存一致性和 SD 文件

VDMA 写入 DDR 后，PS 在读取像素前对对应缓冲区执行 `Xil_DCacheInvalidateRange`，避免 CPU 读到旧缓存。FatFs 挂载成功后，程序创建 `0:/capture.bmp`，写入 54 字节 BMP 头和像素数据，执行 `f_sync` 与 `f_close`，并核对最终写入长度。

早期一次诊断文件打开返回 `FR_INVALID_NAME`。后续程序先明确挂载 FatFs 卷，再使用卷路径 `0:/...`；最终 BMP 文件创建、同步和关闭均成功。

## 本次验证证据

- `[CAM] SCCB chip ID read=0x5640, expected=0x5640`
- `[CAM] OV5640 initialized at 1024x768.`
- `[VDMA] S2MM armed; starting the camera stream now`
- `[CAPTURE] one frame received; pending=0x00001000`
- `[SD] creating 0:/capture.bmp, expected size=2359350 bytes`
- `[OK] saved 0:/capture.bmp (2359350 bytes, 1024x768 BMP)`
- `[DONE] capture and SD write completed.`

这证明了一次完整的相机配置、帧写入 DDR、FatFs 文件写入流程。此处核验了 BMP 头部与长度，没有对像素内容做图像质量评估。

## 关键经验

1. 先用串口阶段日志确认程序执行位置，再看下一个失败阶段；不要只根据 Vitis 显示“Running”判断功能已经工作。
2. 摄像头先配置、后启动输出；DMA 必须先准备好接收。
3. 图像格式决定 VDMA 行长。本工程是 RGB24，1024 像素一行必须为 3072 字节；把 RGB565 的 2048 字节误用于 RGB24 会造成尺寸错配。
4. 区分 VDMA 行/帧尺寸告警与 AXI 地址/总线故障；结合状态寄存器、帧完成中断和实际缓冲区长度判断。
5. DMA 与 PS cache 不是自动一致的；DMA 写 DDR 后，CPU 读取前需按范围 invalidate。
6. FATFS 文件访问要在卷挂载成功后进行；串口错误码应同时打印 API 名称、错误值和阶段。
7. JTAG 下载 ELF 是本次调试启动方法；SD 卡保存图像。取卡前先等待 `[DONE]`，再关闭板卡电源。

## 当前功能边界

- 每次启动只自动拍一帧，并覆盖根目录的 `capture.bmp`。
- 尚未加入按键触发、连续拍摄、文件名递增或 JPEG 压缩。
- 本次已在板上验证单帧采集和 FAT32 写卡；没有改造成 SD 卡启动系统。

## 文件与备份说明

本地当前应用源码位于 `camera_test_vitis_xsa2/camera_test/src`。根目录的旧 `README_camera_test.md` 曾标记为“没有位流、没有板上验证”，与本次完成状态不符，现已更新。

指定的 GitHub 仓库 `zsj2007/FPGA` 是公开仓库。应用中的 `src/ov5640` 和 `src/emio_sccb_cfg` 文件带有 MicroPhase 再分发限制，限制将代码复制/发布到其指定用途之外。为避免公开这些受限内容，本次公开快照只包含独立编写的应用入口 `main.c`、README 和本报告；不包含 MicroPhase 驱动、完整 Vivado/Vitis 工程、bitstream、XSA、ELF 或 BMP，因此该快照不能单独重新构建运行。完整可运行工程仍在本机原目录。若取得 MicroPhase 的公开再分发许可，之后可再推送完整工程；否则需使用明确有开放许可的替代驱动。快照地址：`https://github.com/zsj2007/FPGA/tree/main/camera_test_public_snapshot`。

