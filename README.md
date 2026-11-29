# OpenSuperScreen (`oss.exe`)

一个面向局域网（LAN）的**零依赖、纯原生 C++20 高码率 + 高帧率（144Hz/240Hz）远程桌面实验工具**，完整复刻了商业级“超级屏”串流架构中的四大核心设计：

1. **SuperScreen 动态显示协商 (`src/super_screen.hpp`)**
   - 主控端连接时自动上报自身屏幕的物理分辨率与高刷新率（如 `2560x1440 @ 144Hz`）；
   - 支持对接开源 `Virtual-Display-Driver` (`\\.\pipe\MTTVirtualDisplayPipe`) 动态热插拔虚拟显示器，或通过 `ChangeDisplaySettingsExW(..., CDS_FULLSCREEN)` 动态将受控端切换至 1:1 分辨率与高刷新率，断开连接或进程退出时**自动无感恢复**原始分辨率与刷新率。
2. **全链路 D3D11 显存零拷贝采集与色彩空间转换 (`src/gpu_capture.hpp`)**
   - 采用 `IDXGIOutput5::DuplicateOutput1` 抓取桌面合成帧 + `ID3D11VideoProcessorBlt` 在 GPU 内部直接完成 `BGRA -> NV12 (BT.709)` 转换（耗时 `< 0.2ms`），全程 `0` 次 CPU 内存回读，配合 MMCSS (`Games`) 实时线程提权与 `CREATE_WAITABLE_TIMER_HIGH_RESOLUTION` 微秒级定时器稳住 144Hz+ 节拍。
3. **跨显卡零拷贝低延迟硬编硬解 (`src/hw_codec.hpp` + `src/d3d_viewer.hpp`)**
   - 基于 `IMFDXGIDeviceManager` 与硬件 MFT，单文件同时原生支持 **AMD AMF / NVIDIA NVENC / Intel QSV** 的 **HEVC (H.265) / H.264** 零拷贝硬件编码与 D3D11VA 解码；
   - 强制开启 `CODECAPI_AVLowLatencyMode`（0 B帧、0 重排延迟）与窄 VBV 缓冲限幅，主控端采用 `DXGI_SWAP_EFFECT_FLIP_DISCARD` + `DXGI_PRESENT_ALLOW_TEARING`（1 帧延迟直通上屏）。
4. **AVX2 加速 $GF(2^8)$ 里德-所罗门纠错 + 微突发 Pacer + 皮尔逊拥塞识别 (`src/gf256_fec.hpp` + `src/net_transport.hpp`)**
   - 使用 AVX2 `_mm256_shuffle_epi8` 查表实现 `~20 GB/s` 的 $GF(2^8)$ 柯西矩阵 RS-FEC 前向纠错，局域网/Wi-Fi 偶发丢包 **0 RTT 当场恢复**，不卡 144Hz 帧率；
   - 内置 `PearsonBurstCongestionController`：计算发包量与丢包率的皮尔逊相关系数 $r$，区分“Wi-Fi 随机干扰”与“真实队列拥塞”，并在持续过载时自动触发 `FEC Suppression` 熔断冗余包。

---

## 编译方法

直接运行根目录下的 `build.bat`（自动调用本机 MSVC x64 + Windows SDK，无任何第三方外部依赖）：

```bat
build.bat
```

产物位于 `build\oss.exe`（单文件绿色可执行程序，可直接拷到局域网任意 Win10/11 电脑运行）。

---

## 快速上手

### 1. 本机一键端到端回环 + 3% 随机丢包压测
```powershell
.\build\oss.exe selftest --fps 144 --bitrate 80 --drop-sim 0.03
```
*(加上 `--headless` 可无窗口纯后台跑吞吐与延迟基准测试)*

### 2. 局域网双机串流
- **在被控端电脑运行：**
  ```powershell
  .\build\oss.exe host --port 19770 --fps 144 --bitrate 100 --allow-superscreen
  ```
- **在主控端电脑运行：**
  ```powershell
  .\build\oss.exe viewer --connect <被控端局域网IP> --port 19770 --fps 144 --bitrate 100 --superscreen match
  ```
  - `--superscreen off`：保持被控端当前分辨率/刷新率直接采集（默认）
  - `--superscreen match`：自动将被控端切换为主控端 1:1 分辨率与高刷，断开自动还原
  - `--superscreen idd`：若被控端装有开源 MttVDD 虚拟显示器驱动，动态创建独立高刷虚拟屏，断开自动移除

### 快捷键（Viewer 窗口）
- `F8`：开关键鼠控制转发（局域网远端连接默认**开启**；本机 `127.0.0.1` 测试默认**关闭**，防止鼠标无限互控）
- `F11`：切换无边框独占全屏
