# Mac Agent 编译与联调交接说明 (MBP 14" M1 Pro)

本目录为 **OpenSuperScreen macOS 原生主控端**，用于以 **120Hz ProMotion + 70–85Mbps HEVC + 0 延迟无损音频** 远控局域网内的 Windows（RX 7800 XT）主机。

## 架构要点
- 与 Windows 被控端共用 `../shared/protocol.hpp`、`../shared/gf256_fec.hpp`（Apple Silicon 自动走 **ARM NEON `vqtbl1q_u8`**）与 `../shared/fec_assembler.hpp`。
- 视频解码：`OssMacEngine.mm` 将 Windows `AMDh265Encoder` 输出的 Annex-B 流转为 HVCC 格式，送入 `VTDecompressionSession` 硬解出 `IOSurface` NV12，直接通过 `CVMetalTextureCache` 零拷贝上屏到 120Hz `MTKView`。
- 网络适配：**100 Mbps 物理局域网**已预设默认 **70 Mbps 视频 + 88 Mbps 线速硬限速 Pacer + 1.5 Mbps 无损 PCM 音频**。

## 一键编译运行（请 Mac Agent 执行）
```bash
cd client-mac
chmod +x build_mac.sh
./build_mac.sh
open build/OpenSuperScreen.app
```

> 如遇到 macOS SDK 版本导致的轻微 Swift/Obj-C++ 警告或头文件签名差异，直接修复并重跑 `./build_mac.sh` 即可；保持 `../shared/protocol.hpp` 结构体与 Windows 端字节对齐一致。
