# Pulse CAD 3D Preview Plugin

为 Windows 现代文件管理器 [**Pulse**](https://github.com/jimmgreen/pulse) 打造的原生 CAD 3D 预览插件，基于 **Pulse Native Plugin SDK（Preview 3 / Windows x64 / C++20）** 与 **OpenCASCADE 7.9.1** 开发。

支持在 Pulse 中**按空格快速预览**常见工业 CAD 文件，并支持一键打开 **60fps Direct3D 11 独立交互窗口** 进行旋转、平移、缩放与实时爆炸视图查看。

---

## 支持格式

| 格式 | 扩展名 | 解析引擎 | 特性 |
| :--- | :--- | :--- | :--- |
| **STEP** | `.step`, `.stp` | OpenCASCADE 7.9.1 (`STEPCAFControl_Reader`) | 保留 XCAF 装配层级与零件颜色、支持中文路径 |
| **IGES** | `.iges`, `.igs` | OpenCASCADE 7.9.1 (`IGESCAFControl_Reader`) | 曲面/实体解析、支持 XCAF 颜色 |
| **BREP** | `.brep`, `.brp` | OpenCASCADE 7.9.1 (`BRepTools::Read`) | OCCT 原生 B-Rep 拓扑实体与边线 |
| **STL** | `.stl` | 内置零依赖 Binary / ASCII 解析器 | 毫秒级解析、连通体自动拆分 |

---

## 核心特性

- **按空格快速预览（Quick Preview & Details 面板）**
  - Direct3D 11 4× MSAA 离屏渲染（自动 Hardware + WARP 软件回退），三点工作室光照 + 清晰 B-Rep 拓扑轮廓线（自动过滤圆柱周期接缝线）。
  - 内置线程安全 LRU 位图缓存，二次预览毫秒级响应。
- **独立 60fps 3D 交互查看器**
  - 在 Pulse 中选中任意 CAD 文件，按 **`Ctrl + Alt + 3`** 或右键点击 **「3D 交互查看 CAD 模型」** 即可打开。
  - 支持鼠标旋转、平移、缩放、标准视角切换、线框/边线切换与**实时爆炸视图**（含 60fps 动画展开及 0%–100% 无级滑块）。
- **进程级崩溃隔离（绝不连累 Pulse 主进程）**
  - 采用 **薄插件 DLL (`pulse_cad_preview.dll`, ~70 KB) + 独立无窗口隔离进程 (`cad_worker.exe`, ~18.3 MB)** 架构。
  - 通过匿名共享内存 (`CreateFileMappingW`) + `PROC_THREAD_ATTRIBUTE_HANDLE_LIST` 最小句柄继承 + Win32 Job Object (`KILL_ON_JOB_CLOSE`) 通信；每 20ms 轮询取消状态，切换文件立即终止后台解析。
  - 即使遇到损坏或畸形的 STEP/IGES 文件导致几何内核异常，也仅终止子进程，Pulse 宿主毫发无损。

---

## 3D 交互查看器快捷键与操作

| 操作 | 鼠标 / 快捷键 / 工具栏 |
| :--- | :--- |
| **旋转（Orbit）** | 鼠标 **左键拖拽** |
| **平移（Pan）** | 鼠标 **右键拖拽**、**中键拖拽**，或 **`Shift + 左键` 拖拽** |
| **缩放（Zoom）** | **鼠标滚轮**；**左键双击** 或 **`R`** 复位视角 |
| **3D 导航块（ViewCube）** | 视口右上角 3D 立方体：点击面（`上 XY` / `下 -XY` / `前 XZ` / `后 -XZ` / `右 YZ` / `左 -YZ`）、棱或角平滑切换视角 |
| **平面 / 标准视角快捷键** | 连按 **`X`+`Y`**（`XY` 俯/仰翻转）、**`X`+`Z`**（`XZ` 正/后翻转）、**`Y`+`Z`**（`YZ` 右/左翻转）；或单键 `1` 正视 / `2` 后视 / `3` 右视 / `4` 左视 / `5` 俯视 / `6` 仰视 / `0` 或 `7` 等轴测（支持小键盘） |
| **投影** | 默认**正交**；在预览右下角点击「正交」或「透视」，独立查看器使用工具栏上的投影开关 |
| **装配体树与双向高亮** | **`Shift + T`** 开关左侧装配树；点击树节点高亮对应零件或子装配，**左键单击** 3D 零件自动高亮并定位树节点（爆炸态同样支持） |
| **隐藏和显示** | **`H`** 隐藏选中的零件或子装配；**`Shift + H`** 在全部可见时隐藏全部，已有隐藏项时恢复全部 |
| **爆炸视图** | 点击工具栏 **「爆炸视图 (B)」** 或按 **`B` / `Space`** 动画展开/收回；拖动顶部 **0%–100% 滑块** 或按 `+`/`-` 无级调节 |
| **线框 / 边线** | **`W`** 切换线框模式；**`E`** 切换拓扑边线；**`Esc`** 关闭窗口 |

---

## 架构总览

```text
Pulse (pulse.exe)
  └── pulse_cad_preview.dll  (薄 ABI 适配层 / LRU 缓存 / 20ms 取消轮询 / 命令注册)
        │  匿名共享内存 (16 MiB BGRA) + Win32 Job Object (KILL_ON_JOB_CLOSE)
        ▼
      cad_worker.exe         (隔离进程 / 静态链接 OCCT 7.9.1 / STL 解析 / D3D11 渲染与交互窗口)
```

---

## 终端用户安装（从 GitHub Releases）

> 要求：Windows 10/11 x64，且本机安装的 Pulse 支持 **Native Plugin SDK Preview 3**。

从 [Releases](https://github.com/qiming10/cad_viwer_pulse_plugin/releases) 下载对应版本的 3 个文件到同一目录：
- `pulse-cad-preview-vX.Y.Z.pulse-ext`
- `pulse-cad-preview-vX.Y.Z.sig.json`
- `publisher.public.blob`

使用 `jimmgreen/pulse` 仓库中的官方扩展管理工具 `tools/extensions` 安装（请以 Release 页面公布的 64 位发布者指纹为准）：

```powershell
$PulseExe = "C:\Program Files\Pulse\pulse.exe"
$ToolsDir = "C:\Path\To\pulse\tools\extensions"
$Fingerprint = "<Release页面公布的64位发布者指纹>"

# 1. 信任发布者公钥（首次安装只需执行一次）
python "$ToolsDir\package_signing.py" trust `
  --store "$env:LOCALAPPDATA\Pulse\extensions" `
  --public-key ".\publisher.public.blob" `
  --fingerprint $Fingerprint

# 2. 校验签名与完整性
python "$ToolsDir\pulse_ext.py" --pulse $PulseExe verify ".\pulse-cad-preview-vX.Y.Z.pulse-ext" `
  --signature ".\pulse-cad-preview-vX.Y.Z.sig.json" `
  --policy "$env:LOCALAPPDATA\Pulse\extensions\signature-policy.json"

# 3. 安装并启用（需显式同意 --allow-native）
python "$ToolsDir\pulse_ext.py" --pulse $PulseExe install ".\pulse-cad-preview-vX.Y.Z.pulse-ext" `
  --signature ".\pulse-cad-preview-vX.Y.Z.sig.json" --allow-native

python "$ToolsDir\pulse_ext.py" --pulse $PulseExe enable community.cad-preview --allow-native
```

执行完成后，**彻底退出（含系统托盘）并重启 Pulse** 即可生效。

---

## 从源码构建

### 环境要求
- Windows 10/11 x64
- Visual Studio 2022 / 2026（含 **Desktop development with C++** x64 工具链）
- CMake ≥ 3.25、Ninja、Git、Python 3.10+

### 1. 拉取依赖源码（全部位于项目 `third_party/` 内，不依赖全局 vcpkg）

```powershell
# 1) 拉取 Pulse SDK 头文件与打包脚本
git clone --depth 1 https://github.com/jimmgreen/pulse.git third_party/pulse

# 2) 拉取固定版本 OpenCASCADE 7.9.1 (V7_9_1)
git clone --depth 1 --branch V7_9_1 https://github.com/Open-Cascade-SAS/OCCT.git third_party/occt-src
```

### 2. 在项目内编译精简静态版 OpenCASCADE 7.9.1

仅构建 `TKDESTEP` / `TKDEIGES` / `TKXCAF` / `TKMesh` / `TKPrim` 及其传递依赖，零外部第三方依赖，安装至 `third_party/occt-install/`：

```powershell
.\scripts\build_occt.ps1
```

### 3. 编译插件并运行全格式端到端测试

`CMakeLists.txt` 会自动检测 `third_party/occt-install/cmake` 并精确匹配 OpenCASCADE 7.9.1：

```powershell
.\scripts\build.ps1 -RunTests
```

产物位于 `build/bin/`：
- `pulse_cad_preview.dll`
- `cad_worker.exe`
- `cad_preview_test.exe`（自动测试 Pulse ABI 导出、7 个扩展名注册、STL/STEP/IGES/BREP 中文路径渲染、预乘 BGRA 校验、LRU 缓存、取消响应及多部件爆炸视图）

---

## 打包、签名与发布

一键打包、使用本地 Windows CNG RSA-2048 密钥签名，并生成可直接上传至 GitHub Releases 的 `release/` 目录（附带 `-BundleVcRedist` 可将 MSVC CRT 运行库一并打入包内，免去目标电脑额外安装运行库）：

```powershell
.\scripts\make_release.ps1 -PulseExe "C:\Program Files\Pulse\pulse.exe" -Version "0.1.0" -BundleVcRedist
```

- 签名密钥保存在 `local-signing-key/`（已在 `.gitignore` 中排除），**切勿提交或公开 `private.blob`**。
- 生成的 `release/` 包含 `.pulse-ext`、`.sig.json`、`publisher.public.blob` 与自动生成的 `RELEASE_NOTES.md`。

---

## 致谢与第三方许可

- [**Pulse**](https://github.com/jimmgreen/pulse)：Native Plugin SDK（Preview 3）及扩展工具链。
- [**Open CASCADE Technology (OCCT) 7.9.1**](https://github.com/Open-Cascade-SAS/OCCT)：采用 **LGPL 2.1 with OCCT Exception** 许可协议，分发包内已附带完整许可声明。
