# uefi-opd2601 — OPPO Pad 6（天玑 9500s / MT6991Z）UEFI 固件覆盖层

本仓库为 **OPPO Pad 6（`OPD2601`，联发科天玑 9500s / MT6991Z）** 提供 Mu-Silicium / UEFI 固件层源码覆盖，
基于 [`localhosts-A/UEFI-Dali`](https://github.com/localhosts-A/UEFI-Dali) 固定提交
`58729eb922b608b3691fbc59c04b2f35e0de75d2`（见 `ci/base-revision`），用于通过 UniXNU Format-2 框架
（`board.toml [firmware]`）加载 DarwinBoot 与 UniXNU。

> **当前状态：仅完成源码级移植与主机侧校验，未在 OPPO Pad 6 真机上启动或刷机验证。**
> 它也不是小米平板 6S / REDMI K80 Ultra（`dali`）可直接混刷的固件。

---

## 一、不可逾越的刷机与操作红线

- **绝不写入** `lk`、`preloader`、`tee`、`vbmeta`、`dtbo`、`scp`、`sspm`、`mcupm`、`logo`、`gz` 分区。
  保持原厂 `vbmeta` 与 AVB 校验链不变，不要全局关闭验证启动。
- 本仓库脚本（`prepare-workspace.sh`、`build-all.sh`、`pack_boot.py`）**绝不调用 `fastboot` 或 `adb`**，
  只生成主机侧文件。
- `pack_boot.py` 的 `--target-partition` 仅允许 `boot`、`boot_a`、`boot_b`，并额外拒绝任何包含红线子串的名字。
- 真机测试只应在**确认当前 OPPO 固件支持单次临时引导**的前提下尝试（很多联发科机型不支持或忽略
  `fastboot boot`；OPPO Pad 6 是否支持**尚未验证**）。
- `DiagnosticBdsDxe` 默认 **`mAutoFastboot = FALSE`**（即使 FAT 上没有配置文件也不会自动重启进 fastboot）。
  只有手工放置 `\EFI\UniXNU\opd2601-boot.conf` 显式开启后才会走 RGU 重启，且参数按 FDT `reboot-mode` 校验、
  写入回读、失败回滚，超时限制 2–31 秒。
- 构建前必须用 OPPO Pad 6 的**实时 FDT**（`/sys/firmware/fdt`）运行 `UniXNU-opd2601/scripts/apply-board-fdt.py`。
  仓库自带的 `memory@0` 默认是 `status = "disabled"` 占位，固件 preflight 会拒绝在未填真实 DRAM 窗口时编译。

---

## 二、阶段 1（Stage-1）功能范围

本阶段目标是 **iPadOS 27.0.1（XNU `12377.121.6`，arm64e，4 KiB 页）内核启动 bring-up + GOP 物理显存文字控制台**。

- **CPU / 电源**：ARMv8 PSCI（`smc`）；沿用 `PollingCpuLib`，不让 CPU 在未验证的 `WFI` 唤醒路径休眠。
- **定时器**：`USE_PHYSICAL_TIMER = 0`（走 VirtCounterLib），并设 `PcdTimerFreqOverwrite = 13 MHz` 作为
  `CNTFRQ_EL0` 未就绪时的回退（与 MT6991 DTS `clock-frequency = <13000000>` 一致）。
- **内存发现与保留**：`PlatformLib.c` 从 FDT 动态扫描所有 `device_type = "memory"` 节点作为 DRAM bank，
  排除 `reserved-memory`、`/memreserve/`、pkvm、`linux,initrd` 和带 `alloc-ranges` 的动态池后，为 UEFI arena
  （FD + Stack + FDT + 256 MiB DXE Heap，共 328 MiB footprint）与 `"XNU RAM"` 池选互不重叠的区间。
  默认 arena 在 `0xC0000000`，实际打包/构建前由实时 FDT 脚本重算并同步。
- **XNU 内存交接**：`"XNU RAM"` 以 `AddMem` + `SYS_MEM` + `Conv`（`EfiConventionalMemory`）加入 UEFI 内存池。
  DarwinBoot 从 UEFI 分配器按 `darwinboot-memory-size`（`owned_memory_size` 写入 ADT，脚本默认封顶 1 GiB）
  申请连续物理窗口。显存区域以 `MEM_RES` + `Reserv` 映射为 `Display Reserved`，避免被分配器当普通内存。
- **显示（GOP）**：`Opd2601DisplayDxe` 优先读 FDT `simple-framebuffer`（宽/高/stride），再从 PlatformLib 已映射且
  验证覆盖完整的 MT6991 EXDMA 寄存器区间做**只读**扫描（校验使能位、非旋转/缩放、尺寸与 pitch 边界、地址落在
  `Display Reserved` 内）。**绝不写 DSI/OVL/mutex/时钟寄存器。** 文字输出通过 GOP 供 UEFI 控制台与 DarwinBoot
  `-uketextconsole` 使用；若面板为命令模式且 LK 不做自动刷新，画面能否持续刷新需真机实测。
- **日志串口**：`RamoopsSerialPortLib` 改为纯模块内部 64 KiB RAM 环形缓冲，**不写任何硬编码物理 pstore 地址**。
  因此阶段 1 的内核/固件诊断主要依赖屏幕 GOP 文字控制台，串口日志本仓库不对外声称可用。
- **按键**：
  - PMIC 电源键/音量下：MT6363 `TOPSTATUS`（`0x1E`），通过 SPMI SWINF2 **只读**流程访问（先校验 FDT
    `mediatek,mt6991-spmi`、`spmi-dev-mask` bit4=0 即 SID4 使能、`mt6363keys` 存在且 `power` 键码为 `116`；
    不强求 `home` 键码，因为 OPPO 官方 DTS 为 `115`）。电源键 bit1 低发回车（菜单确认），音量下仅在 FDT 没有
    有效 GPIO 音量下键时作为回退。一旦读超时立即停用 PMIC 读取。
  - GPIO 键：按 `gpio-keys` compatible 找 `linux,code` 114/115 的子节点，核对 `gpios` phandle 属于
    `mediatek,mt6991-pinctrl` 的 `"gpio"` `reg` 区间（`0x1002d000`），只读检查 DIR/MODE，不改引脚复用或上下拉。
    DIN 用 MT6991 新 PIO 偏移公式 `base + 0x200 + (pin/32)*0x10`（如音量下 GPIO60 → `0x1002d210` bit28）。
- **内嵌 Payload FAT**：`opd2601.fdf` 把框架生成的 `payload.img`（64 MiB FAT）作为只读 RAW 段嵌入 FV，
  `Opd2601PayloadDxe` 将其发布为只读 `BlockIo`（写入返回 `EFI_WRITE_PROTECTED`）供 DarwinBoot 读取
  `EFI/UniXNU/Payloads/kernel.macho` 和 `kernel.macho.adt`。

---

## 三、准备 UEFI 工作区

主机依赖：`git`、`python3`（建议 3.11+）、`clang`、`ld.lld`/`llvm-objcopy`、`lz4`、`make`、`dtc`（跑测试用）。
需要能访问 GitHub 拉取子模块。

```sh
./scripts/prepare-workspace.sh --dir "$PWD/work/uefi"
```

该脚本会：

1. 克隆 UEFI-Dali 并切到 `ci/base-revision`（`58729eb...`），关闭 sparse-checkout 确保补丁和 `mkbootimg.py` 完整。
2. 初始化并校验子模块精确提交（`Mu_Basecore` = `3c9c7b2e...`，`Common/Mu` = `b8d46c71...`，
   `Common/Mu_OEM_Sample`、`Silicium-ACPI`）以及 `Mu_Basecore` 内的 `libfdt` / `mipisyst` / `libspdm` / `oniguruma` / `brotli` 子模块。
   其中 `MdePkg.dec` 与 `SecurityPkg.dec` 无条件把 MipiSysT、libspdm 头目录列入 `[Includes]`，即使 `ENABLE_SECUREBOOT=0` 也必须初始化这两个子模块，否则 EDK2 AutoGen 直接报 `error 000E`；只有 `OpensslPkg` 的 OpenSSL 源码在 `ENABLE_SECUREBOOT="0"` 下无需拉取。
3. 给 `Mu_Basecore` 打上 `Resources/MuPatches` 中精确的 6 个补丁，并用 `tools/verify_mu_patches.py` 逐字节核验。
4. 把 `overlay/.` 拷入工作区并跑 `sync_layout.py --check-internal`。

---

## 四、构建与打包（绝不刷机）

### 一键全流程（含 XNU 内核编译）

需要先自行准备 UniXNU 主框架仓库，以及 XNU arm64e 构建所需的工具链环境和 iPadOS `27.0.1` 原版
`kernelcache`（`--kernelcache`）或 IPSW（`--ipsw`）。

```sh
./scripts/build-all.sh \
  --fdt /path/to/live-fdt.dtb \
  --stock-boot /path/to/stock-boot.img \
  --unixnu /path/to/UniXNU \
  --unique-chip-id <HEX> \
  --kernelcache /path/to/kernelcache \
  --target-partition boot_b
```

执行顺序：

1. **同步实时 FDT 内存布局**：`apply-board-fdt.py --write --uefi-dir ...` 更新板级仓库 `dts`/`board.toml` 以及 UEFI
   工作区 `opd2601.toml`、DSC `PcdCPUCoresStackBase`、`Mt6991PlatformLib.h` 宏；随后 `--check` 与
   `sync_layout.py --fdt ... --check` 双重验证 arena 不撞任何保留区。
2. **UniXNU 框架构建**：`unixnu defconfig` 后执行 `unixnu build ... kernel package payload firmware`。
   已核对框架 `cli.py` 的 `cmd_build`：无论参数顺序如何，内部固定按 `kernel → package → payload → firmware`
   执行，保证 `payload.img` 先于固件 preflight 生成并被打入 FD。
3. **打包 boot v4**：`pack_boot.py` 交叉汇编 `Opd2601Shim.S`（严格 4096 字节、标准 ARM64 Image 头、
   `image_size = 4096 + 0x4000000`），拼接 64 MiB FD，用 `lz4 -l -c` 传统 LZ4 压缩并用 `lz4 -d -c` 做往返一致性
   比对，再以 `--stock-boot` 的前 4096 字节为模板生成 boot header v4（偏移 8 写压缩大小、偏移 12 写 0、偏移
   1580 写 0），整体按 4 KiB 对齐，并校验不超过 `--limit`（默认 64 MiB）。

产物在 `out/opd2601-boot/`：`UniXNU-opd2601-uefi-boot.img`、`SHA256SUMS`、`pack-report.json`、`layout.json`。

### 使用已预编译的内核 Mach-O

若你已经有交叉编译好的 `kernel.macho`（跳过 XNU 编译，但仍跑 package/payload/firmware 并内嵌 FAT）：

```sh
./scripts/build-all.sh --fdt live.dtb --stock-boot boot.img \
  --unixnu /path/to/UniXNU --kernel /path/to/kernel.macho --unique-chip-id <HEX>
```

### 仅重新打包已有 FD

```sh
python3 tools/pack_boot.py --uefi work/uefi --target DEBUG \
  --stock-boot boot.img --fdt live.dtb --target-partition boot_b --out out/pack
```

---

## 五、主机侧验证命令与边界

```sh
python3 tools/check_overlay.py
python3 tools/sync_layout.py --check-internal
python3 -m unittest discover -s tests -v
python3 tests/check_c_syntax.py --workspace "$PWD/work/uefi"   # 需先运行 prepare-workspace.sh
```

`tests/check_c_syntax.py` 会在临时目录生成语法检查专用的 PCD/AutoGen 桩头（不影响真实构建），用真实
Mu/EDK II、Silicium 和 MT6991 头文件对全部 9 个 C 翻译单元跑 `clang --target=aarch64-none-elf -Werror` 语法检查。

已实测在 Linux 上用 BaseTools + `CLANGPDB` 完整编译链接出 **67,108,864（64 MiB）字节**的 `SILICIUM_UEFI.fd`
（FV 头在偏移 `0x0`、`_FVH` 签名在 `0x28`，exit 0）。但那次验证用的是 `--skip-preflight` 和**合成测试 FAT**（默认 `FD_BASE`），
**产物不能用于启动或刷机**。真正的固件 preflight 在 `memory@0` 仍为 `status="disabled"` 时会正确拒绝（exit 1）。

详细已通过项与**尚未做**的验证（内嵌真实 `payload.img` 的可引导 FD、ABI 正确的 XNU `kernel.macho`、真机启动与刷机）请阅读
[`docs/host-validation.md`](docs/host-validation.md)。

## 许可证

BSD-2-Clause-Patent（见 `LICENSE` 与 `LICENSE.upstream`）。上游 UEFI-Dali、Mu、EDK II 与 Silicium 的原有版权与
许可证声明保持不变。
