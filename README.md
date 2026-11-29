# OpenSuperScreen (`hyperdesk`)

一个专为 **Apple Silicon Mac (`MBP 14" M1 Pro 120Hz`) $\rightarrow$ Windows (`RX 7800 XT`) · 100Mbps 百兆局域网** 深度定制的开源低延迟远程桌面，现已完整实现 **HoloSplit（全息双流正交分解 + 时空渐进固化）** 架构：

1. **HoloSplit 双流正交分解 (`shared/holosplit_codec.hpp` + `src/holosplit_host.hpp`)**
   - 绕开 AMD RDNA 3 硬件缺少 `HEVC 4:4:4` 的物理限制：动态画面走 **120Hz HEVC 硬编硬解**，发送前自动剥离 **`HEVC FD_NUT(38)` 填充字节** 并修正 `CODECAPI_AVEncCommonQualityVsSpeed=0` 极速档；
   - **DXGI Dirty/Move Rect 增量无损层**：零常驻整屏哈希与整屏拷贝，重运动态自动暂停回读，滚动通过 `HoloMoveCopy` 直接复用已确认像素，局部静止 `≥ 3` 帧按需回读并经独立 2ms 工作线程做 **可逆 `Sub-Green` + JPEG-LS `MED` + RLE/LZ 打包**，配合 `session_id` + 单调 `frame_id` + `HoloStateAck` 丢包重传，实现 $\text{MSE}=0$ 真无损 RGB 4:4:4 补清；
   - **零带宽 `CfL` 亮度引导色度超分 & 3 点真机计时 (`client-mac/Sources/OssMacEngine.mm`)**：M1 Pro Metal Shader 实时做 $3\times 3$ 局部线性色度超分，并挂载 `MTLDrawable.presentedTime` 统计收齐帧 → VideoToolbox 回调 → 屏幕上屏玻璃端到端延迟。
2. **88Mbps 线速硬限流 + 多分组 Path-MTU 纠错 (`src/net_transport.hpp` + `shared/fec_assembler.hpp`)**
   - 动态大关键帧自动拆分为多个每组 `≤ 200` 分片的独立 $GF(2^8)$ RS-FEC 组，严格保持每个 UDP 包 `≤ 1392B < MTU`，并以 Pacer 队列估算毫秒数闭环调控码率与关键帧合并。
3. **SuperScreen + Zero-Hertz + ProMotion + 无损音频**
   - 支持动态切换 16:10 虚拟屏/物理屏并断连还原；静止自动降至 2 FPS 保活，画面一动 0ms 瞬回 120Hz；Mac 端事件驱动直连 24–120Hz ProMotion，附带 48kHz 无损 PCM 音频与自动发现。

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
