# WX50 RITUAL OS (v8.0)

> **将一台十年前的索尼卡片机 Sony Cyber-shot DSC-WX50 改造成一台纯正的复古胶片相机**  
> 灵感源自佳能魔灯生态的 **The Ritual / M-Film**，色彩科学基于 **SpektraLab 81 波长胶片模拟** 与 **多尺度高斯有机银盐颗粒引擎**。

[![License: MIT](https://img.shields.io/badge/License-MIT-amber.svg)](LICENSE)
[![Target](https://img.shields.io/badge/Target-Sony%20DSC--WX50%20(CXD4132)-blue.svg)](#硬件平台与技术原理)
[![Zero-Flash](https://img.shields.io/badge/Install-Zero--Flash%20%2F%20Reversible-green.svg)](#快速安装到-sony-dsc-wx50)

---

## 核心亮点

- **零刷机、100% 可逆双系统**：仅向相机可写分区 `/setting` 放入轻量引导与 `LD_PRELOAD` 钩子，**绝不触碰任何只读系统闪存**；启动脚本自带 `/bin/true` 预检自愈机制。
  - **插胶片卡开机** → 自动进入独立的 **WX50 RITUAL OS** 复古取景器；
  - **拔卡 / 换普通卡 / 插 USB** → 100% 恢复纯原厂索尼系统。
- **索尼原生渲染管线 Hook（永久零卡死、零闪烁、零原厂 UI 打架）**：
  - 劫持 `libObj.so` 中 `GrmScreen` 主虚表 `vtable[9]`，在索尼自己的 `GraphicsEngine` 线程硬件 DMA 翻页前完成无缝合成，彻底废除跨线程 Swap 死锁；
  - 结合官方 `UXEngine` 图层静默，彻底隐藏原厂电池/直方图/可拍张数图标，原厂光学变焦、自动对焦、测光与硬件闪光灯 100% 流畅可用。
- **16 卷精准校准胶片配方**：包含 Kodak Portra 400/800、Gold 200、UltraMax 400、Ektar 100、电影卷 Vision3 **5219 (500T) / 5207 (250D) / 5213 (200T) / 5203 (50D)**（带高光红橙辉光 Halation）、Fujicolor C200、**富士业务 400**、Pro 400H、X-TRA 400，以及 **Ilford Pan 200 / Pan 400 / Delta 3200** 银盐黑白卷。
- **真·多尺度高斯有机银盐颗粒引擎（Dehancer / FilmConvert 同款思路）**：
  - 预生成三层乳剂高斯纹理（微锐银盐微晶 + 紧实有机团簇 + 彩色负片低频染料云），按 `1.2M / 2K / 16M` 分辨率自适应 135 胶片物理颗粒尺度，遵循真实胶片 H&D 密度响应（暗部/中灰饱满立体、纯黑与高光柔和收敛），彻底告别数码彩噪与方块感。
- **全链路 YCbCr 直通 3 核 ARM11 流水线引擎**：
  - 在 3 核 ARM11 (`CXD4132`) 上实现 `Core 0 解码 || Core 1 YCbCr 直通 32³ Bayer 抖动 LUT + 有机颗粒 + 石英日期印 || Core 2 编码` 满血并行，100% 跳过 `libjpeg` 的 YCbCr↔RGB 双向转换，**4MP 2K 高画质仅 ~7 秒出片，`1.2M SNAP` 仅 ~2–3 秒**！
- **完整暗房仪式体验**：
  - 拍完立刻切入**全黑暗房冲印屏**并防误触锁屏，冲完自动解锁恢复拍摄；
  - **4 分页暗房菜单**：`[FILM]`（16 卷胶片） / `[GRAIN]`（5 档颗粒） / `[EV]`（5 档线性胶片曝光+高光肩部滚降） / `[LAB]`（盲拍模式、日期印、框线、画质、换卷、一键临时切回原厂）；
  - **物理照片隔离与专属机内相册**：胶片成片独立存于 `MFILM\PHOTOS\R01_xxxx.JPG`（永不覆盖旧照），`PLAY ▶` 键进入专属相册，`RITUAL` 盲拍模式下自动封印相册。

---

## 真·有机银盐颗粒效果预览（100% 局部放大）

| 4 档颗粒渐变对比（OFF / LOW / HIGH / HEAVY Delta3200） | 彩色负片（业务 400）& 黑白银盐（Ilford Pan 400）实拍放大 |
| :---: | :---: |
| ![4 档有机银盐颗粒对比](docs/grain_compare.png) | ![彩色负片与黑白银盐放大](docs/grain_realphoto.png) |

---

## 硬件平台与技术原理

- **目标机型**：Sony Cyber-shot **DSC-WX50**（SoC `CXD4132`，3× ARM11 MPCore ARMv6 无 VFP，Linux `2.6.29.6-rt24-alp_nl`，~45MB RAM，Model ID `0x21020021`）。
- **核心架构**：

```mermaid
flowchart LR
    Boot["开机 /setting/env.txt + dmode"] --> Wrapper["/setting/bin/im.elf\n(/bin/true 预检自愈)"]
    Wrapper --> Hook["LD_PRELOAD libritual_hook.so\n(运行于 im.elf 进程内)"]
    Hook --> UI["InfraInput 按键拦截\n+ GrmScreen vtable[9] 原生线程合成"]
    Hook --> FS["Fsys_Open/Write/Close\n<1us 零阻塞环形队列"]
    FS --> Worker["后台冲印线程\n(MFILM/PHOTOS 物理隔离)"]
    Worker --> Engine["/mnt/ritual_arm (3核流水线)\nYCbCr 直通 32³ LUT + 有机银盐颗粒"]
```

---

## 仓库目录结构

```text
wx50-ritual-os/
├── README.md                    # 项目总览
├── MANUAL.md                    # 完整复古胶片相机使用手册
├── LICENSE                      # MIT 开源协议
├── src/
│   ├── ritual_hook.c            # 核心 LD_PRELOAD Hook（UI / 按键 / 渲染管线 / Fsys 拦截 / 相册）
│   ├── ritual_engine.c          # 3 核全链路 YCbCr 直通冲印引擎 + 多尺度有机银盐颗粒
│   ├── sony_so.ld               # 定制 2-PT_LOAD ARMv6 动态库链接脚本
│   └── hook.map                 # 符号导出版本脚本
├── scripts/
│   ├── install_fresh_wx50.py    # 全新 DSC-WX50 一键无损部署脚本
│   ├── uninstall_wx50.py        # 一键彻底卸载还原脚本
│   ├── read_diag.py             # 只读日志与系统诊断脚本
│   ├── rebake_all_calibrated.py # 16 卷 SpektraLab / Ilford .LUT 校准烘焙脚本
│   ├── build_engine.ps1         # Zig 交叉编译 ARMv6 静态引擎 ritual_arm
│   └── build_hook.ps1           # Zig 交叉编译 ARMv6 2-PT_LOAD libritual_hook.so
├── prebuilt/
│   └── libritual_hook.so        # 预编译 v8.0 Hook（仅适用于 Sony DSC-WX50）
├── sdcard_kit/
│   └── MFILM/                   # 直接复制到 SD 卡根目录即可使用
│       ├── RITUAL.BIN           # 预编译 v8.0 3 核冲印引擎
│       ├── CONFIG.TXT
│       ├── STOCKS/*.LUT         # 16 卷校准胶片 LUT
│       └── 使用手册.md
└── docs/                        # 效果演示图
```

---

## 快速安装到 Sony DSC-WX50

> [!WARNING]
> 本项目预编译文件与内部偏移仅针对 **Sony DSC-WX50** 验证通过，**切勿直接刷入其他型号相机**！操作前请确保相机电池电量充足。

### 准备工作
由于版权限制，本仓库**不包含**索尼官方固件与第三方工具，请先自行准备：
1. 克隆 [Sony-PMCA-RE](https://github.com/ma1co/Sony-PMCA-RE) 到仓库根目录 `Sony-PMCA-RE/`，并安装其 Python 依赖；
2. 使用 `Sony-PMCA-RE` 为你的 `DSC-WX50` 生成对应的 `DSC-WX50_updatershell.fdat` 放在仓库根目录。

### 两步一键部署
1. **将新相机开机通过 USB 连电脑（大容量存储模式），运行一键安装脚本**：
   ```powershell
   python scripts/install_fresh_wx50.py
   ```
   相机屏幕弹出升级确认提示时按 **OK**（进入升级模式后屏幕黑屏属正常），等待输出 `INSTALL COMPLETE & PRETEST PASSED!`。
2. **拷贝胶片 SD 卡套件**：
   将本仓库的 `sdcard_kit/MFILM` 整个文件夹复制到相机 SD 卡根目录。
3. **安全弹出 USB、重启相机**，约 3 秒即自动进入 **WX50 RITUAL OS v8.0**！

### 一键卸载还原
拔掉胶片 SD 卡即可 100% 回到纯原厂模式；如需永久删除 `/setting` 内的引导文件，连接 USB 后运行：
```powershell
python scripts/uninstall_wx50.py
```

---

## 快捷操作与详细说明

完整按键图谱、16 卷胶片风味指南、闪光灯联动及排错说明，请查阅 **[MANUAL.md](MANUAL.md)**。

| 按键 | 功能 |
| :--- | :--- |
| **短按 红点录制键** / **左·右键** / **转盘** | 切换 16 卷胶片 |
| **长按 红点录制键** / **`MENU`** | 打开 4 分页暗房菜单 (`[FILM]` / `[GRAIN]` / `[EV]` / `[LAB]`) |
| **上键 (`UP`)** | 切换构图框线 (`3:2` / `XPAN` / `3x3` / `CLEAN`) |
| **下键 (`DOWN`)** | 开关 90 年代石英红橙日期印 |
| **确认键 (`OK`)** | 快捷切换 5 档有机银盐颗粒度 |
| **`? / DEL` 键** | 快捷切换 5 档胶片曝光补偿 (`+2/+1/0/-1/-2 EV`) |
| **回放键 (`PLAY ▶`)** | 打开专属胶片相册（独立于原厂 `DCIM`） |

---

## 从源码编译（开发者）

编译依赖 [Zig 0.14+](https://ziglang.org/)（放在 `tools/zig/zig.exe` 或系统 `PATH`）与 [libjpeg-9f](https://ijg.org/)（解压至 `third_party/jpeg-9f/`）：

1. **编译 3 核冲印引擎 (`RITUAL.BIN`)**：
   ```powershell
   .\scripts\build_engine.ps1
   ```
2. **编译 `libritual_hook.so`**（需先从实机提取 `libc`/`libdl`/`libpthread` 存根放至 `sony_libs/`）：
   ```powershell
   .\scripts\build_hook.ps1
   ```

---

## 致谢与免责声明

- 致谢 [ma1co/Sony-PMCA-RE](https://github.com/ma1co/Sony-PMCA-RE) 提供的索尼升级模式研究工具链；
- 致谢开源胶片色彩科学项目 SpektraLab 与佳能魔灯社区 The Ritual / M-Film 的创意启发；
- **免责声明**：本项目仅供个人学习与老相机复活研究使用，不包含任何厂商受版权保护的固件文件；请自行评估操作风险，作者不对任何设备损坏或数据丢失承担责任。
