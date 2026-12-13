<p align="center">
  <img src="assets/ame-logo.svg" alt="AME." width="480">
</p>

# AM-ASIO-MAD

### 给 Windows 版 Apple Music 接一条原生 ASIO 通道 —— 采样率逐曲跟随

[English](#english) | 中文

> **本仓库是 [yeluo53/AMExclusiveASIO](https://github.com/yeluo53/AMExclusiveASIO) 的衍生版**，
> 并已同步上游 [AntiOblivionis/AMExclusive](https://github.com/AntiOblivionis/AMExclusive) **1.9 "Nocturne"** 底座。
>
> - **一代（AntiOblivionis）**：给 Apple Music 做了 WASAPI 独占输出 + 无损质量锁，并持续维护新版 Apple Music 兼容与播放稳定性（已同步至 1.9 Nocturne）。
> - **二代（yeluo53）**：把输出级换成原生 ASIO，并按曲目设置设备采样率（原版 CLSID 面向 RME 声卡）。
> - **本仓库（三代）**：把 ASIO 设备目标改为 **Merging Audio Device (MAD)**——RAVENNA/AES67
>   网络音频驱动（Neumann MT48 等设备的通路），将 ASIO 输出后端移植到上游 **1.9 Nocturne** 新底座上以支持最新 Apple Music，并把「如何换成任意 ASIO 设备」的方法写清楚（见下文[换成其他 ASIO 设备](#换成其他-asio-设备)）。
>
> 上游版权与 MIT 许可证完整保留。

## 最新更新（v1.9.0-mad）

- **同步上游 AMExclusive 1.9 "Nocturne" 底座**：
  - 支持新版 Apple Music `1.1792.39942.0`（文件版本 `1.7.0.156`）及多版本 CoreMedia 指纹校验，彻底解决旧版在新版 AM 上每 0.25 秒狂刷签名不匹配日志的问题。
  - 继承上游 1.9 的切歌无缝衔接、seek 后无损播放图重绑、解码精度同步、伴生任务身份修复、钩子失效自动熔断与进程退出防挂起（`ProcessLifetime`）。
- **MAD ASIO 输出后端（`AsioExclusiveSink`）适配升级**：
  - 完整对接 1.9 `audio_v2` 协调器契约（`Prepare` / `Pause` / `Resume` / `EndOfStreamComplete`）。
  - 新增创建/启动前双缓冲静音清零防爆音、曲尾双缓冲 EOS 排空防截断、进程退出时跳过阻塞驱动调用防 `AMPLibraryAgent` 僵死，以及开启允许重采样时的冷门采样率回退。

## 它做什么

| | 原始 WASAPI 路线 | 本项目 |
|---|---|---|
| 输出路径 | Windows 音频引擎 → 独占 | **ASIO 直连驱动，绕过 Windows 音频引擎** |
| 采样率 | 面板设多少就是多少（重采样） | **逐曲切换，跟源文件一致** |
| 硬件要求 | 任意音频设备 | **有 ASIO 驱动的设备**（默认 MAD，可改） |

无损质量锁（让 Apple Music 等待最高规格无损流而不是悄悄降级）继承自上游 1.9。

## 需求

- Windows 11 x64
- Apple Music for Windows（已实测验证的包版本：`1.1792.39942.0` x64 / 文件版本 `1.7.0.156`，同时保留上游对 `1.1540.23042.0` / `1.6.4.90` 及 `1.1792.39682.0` / `1.7.0.155` 的多版本指纹表）
  - ⚠️ **版本兼容说明**：构建脚本会自动读取你机器上 Apple Music 的实际安装路径来生成 WinUI 投影。若未来 Apple Music 再次大版本更新导致 CoreMedia 偏移变化，1.9 底座会自动熔断质量锁并保持安全退化，建议届时同步新指纹并重新构建。
- 一个带 ASIO 驱动的输出设备。默认构建面向 **Merging Audio Device (MAD)**，
  即 MT48 / Anubis / Hapi 等经 RAVENNA/AES67 接入的设备。
- 使用 MAD 时：ANEMAN（或 Unite）里需已建立 MAD → 设备的 RAVENNA 流，否则 ASIO 能打开但没有声音。

## 安装（普通用户）

1. 从 [Releases](../../releases) 下载最新 `AMExclusive-Setup.exe`（已按 MAD 编译）。
2. **以管理员身份运行**，选 `1` 安装或覆盖升级（安装/卸载都需要提权）。
3. 安装会重启 Apple Music（正在播放会中断）。
4. 确保 ASIO 通路：MAD 用户先在 ANEMAN 里接好流。
5. 放一首 44.1kHz 的歌，再换 96kHz / 192kHz 的——设备采样率应自动跟随。

**注意：ASIO 是独占的。** Apple Music 走 ASIO 时，其他程序（如 foobar2000）不能同时
占用同一个 ASIO 驱动。

## 自己构建

需要：Visual Studio 2022 Build Tools（含 MSVC v143 + Windows 10/11 SDK）、CMake ≥ 3.24、Git。

```powershell
git clone https://github.com/magua521/AM-ASIO-MAD.git
cd AM-ASIO-MAD\mod
.\scripts\Build-Mod.ps1 -Configuration Release
# 产物: mod\build\dist\AMExclusive-Setup.exe
```

构建脚本会自动用 `Get-AppxPackage` 读取本机 Apple Music 的安装路径传给 CMake，
无需手工填版本。

## 换成其他 ASIO 设备

ASIO 在 Windows 上以 **CLSID** 标识驱动。本项目唯一与设备绑定的就是一处 CLSID，
改成你的设备只需两步：

**第一步：查你设备的 ASIO CLSID**

```powershell
# 列出机器上所有已注册的 ASIO 驱动及其 CLSID
Get-ChildItem "HKLM:\SOFTWARE\ASIO" | ForEach-Object {
    $name = $_.PSChildName
    $clsid = (Get-ItemProperty $_.PSPath).CLSID
    "$name  =>  $clsid"
}
```

例如 Merging Audio Device 注册为 `{C89BD465-0AFA-4B89-B477-D0EDD7A61D87}`，
RME MADIface 系列为 `{F0918C00-B056-4087-88DF-817F245868B2}`。

**第二步：改两处代码**

```cpp
// mod/src/audio_v2/AsioDriverApi.h （文件末尾）
inline constexpr CLSID kMyDeviceAsio = {
    0xC89BD465, 0x0AFA, 0x4B89, {0xB4, 0x77, 0xD0, 0xED, 0xD7, 0xA6, 0x1D, 0x87}};
//   ^ 把查到的 CLSID 按这个格式填进来（前 3 段是十六进制数，最后 8 个字节放数组里）

// mod/src/audio_v2/AsioExclusiveSink.cpp （LoadDriver() 里）
HRESULT hr = CoCreateInstance(asio::kMyDeviceAsio, nullptr, CLSCTX_INPROC_SERVER,
                              asio::kMyDeviceAsio,
                              reinterpret_cast<void**>(&driver));
```

改完重新构建即可。**其余 ASIO 调用全是通用 API**（`getChannels` 只要求 ≥2 路输出、
`canSampleRate`/`setSampleRate` 设采样率、`getBufferSize` 自适应缓冲），
任何合规的 ASIO 驱动都能工作——二代作者已用 RME 验证，本仓库用 MAD 验证。

> 提示：有些 ASIO 驱动是 32 位注册（`HKLM:\SOFTWARE\WOW6432Node\ASIO`），本项目只构建
> 64 位，需要 64 位注册的驱动。

## 与上游的关系

- 代码与概念版权归 **AntiOblivionis** 及 **yeluo53** 所有（MIT）。
- 本仓库在保留上游版权和 MIT 许可的前提下，维护基于最新上游底座（当前为 1.9 Nocturne）的 MAD ASIO 移植版及文档。
- 若上游继续更新（支持后续新版 Apple Music 等），欢迎提 issue 提醒同步。

## 致谢

- [AntiOblivionis/AMExclusive](https://github.com/AntiOblivionis/AMExclusive) —— 独占输出、质量锁与 1.9 Nocturne 底座的原创者
- [yeluo53/AMExclusiveASIO](https://github.com/yeluo53/AMExclusiveASIO) —— ASIO 输出级的原始实现者

---

<a id="english"></a>

# AM-ASIO-MAD (English)

### Give Apple Music on Windows a native ASIO path — per-track sample rate switching

> **Derived from [yeluo53/AMExclusiveASIO](https://github.com/yeluo53/AMExclusiveASIO)**
> and rebased onto upstream **[AntiOblivionis/AMExclusive](https://github.com/AntiOblivionis/AMExclusive) 1.9 "Nocturne"**.
> This repo targets **Merging Audio Device (MAD)** — the RAVENNA/AES67 network audio driver
> (path for Neumann MT48 etc.) — and documents how to retarget it to **any** ASIO device.
> Upstream copyright and the MIT license are fully preserved.

**Highlights (v1.9.0-mad)**:
- Rebased onto upstream AMExclusive 1.9 "Nocturne": verified on Apple Music `1.1792.39942.0` (`1.7.0.156`) with multi-build CoreMedia fingerprints, seek graph rebinding, seamless track transitions, quality-lock mismatch circuit breaker, and exit-time deadlock protection.
- Updated `AsioExclusiveSink` for the 1.9 `audio_v2` coordinator contract (`Prepare`, `Pause`/`Resume`, double-buffer EOS drain, silence-cleared startup buffers, process-exit guard, and optional sample-rate resampling fallback).

**Requirements**: Windows 11 x64; Apple Music for Windows (verified on `1.1792.39942.0` / `1.7.0.156`, plus upstream fingerprints for `1.6.4.90` and `1.7.0.155`); a 64-bit ASIO driver (MAD by default). For MAD, a RAVENNA stream to your device must be established in ANEMAN/Unite first.

**Install**: run `AMExclusive-Setup.exe` from [Releases](../../releases) **as administrator** and choose `1` to install or upgrade. Apple Music will be restarted by the installer. ASIO is exclusive — no other app can use the same ASIO driver while Apple Music plays.

**Build**: needs VS 2022 Build Tools (MSVC v143 + Win10/11 SDK), CMake ≥ 3.24.
Run `mod\scripts\Build-Mod.ps1 -Configuration Release`. The build script auto-detects your installed Apple Music package path.

**Retarget to another ASIO device**: an ASIO driver is identified by its CLSID under `HKLM:\SOFTWARE\ASIO\<DriverName>`. Edit the CLSID constant in `mod/src/audio_v2/AsioDriverApi.h` and its `CoCreateInstance` call in `mod/src/audio_v2/AsioExclusiveSink.cpp` (`LoadDriver()`), then rebuild. Everything else uses generic ASIO APIs.

**Credits**: [AntiOblivionis](https://github.com/AntiOblivionis/AMExclusive) (original exclusive output, quality lock, and 1.9 Nocturne base), [yeluo53](https://github.com/yeluo53/AMExclusiveASIO) (original ASIO sink implementation).

## License

MIT — see [LICENSE](LICENSE). Upstream copyright notices are preserved.
