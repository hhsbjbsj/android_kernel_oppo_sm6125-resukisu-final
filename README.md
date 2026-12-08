# PCHM30 (OPPO A11 / A11x, SM6125) — Android GKI 6.12 主线开源路线工作区

借鉴 [Giovix64/googlebook-nabu](https://github.com/Giovix64/googlebook-nabu) 的架构范式（**Google ACK `android16-6.12-lts` + Linux 主线 SM6125 驱动 + Mesa Turnip GPU + Cuttlefish/AOSP 开源 HAL**），并针对 PCHM30 单 `boot.img` 分区结构优化（核心启动驱动直接 `=y` 内置，避免 `vendor_boot` 模块加载与 KMI 签名折腾）。

## 为什么选择「云端编译 + 本地真机调试」？（效率评估结论）
- **本机硬件**：`i5-10400F` (6C/12T) + `15.9 GB RAM` + Windows 环境（WSL2 编译 6.12 + Clang 极易吃满 16GB 内存并触碰 C 盘虚拟磁盘，且本地访问 `android.googlesource.com` 存在网络限流）。
- **云端 GitHub Actions (`ubuntu-24.04` + `Clang 18` + `LLD 18` + `ccache` + Stage 1 `LTO_NONE`)**：
  - 零 C 盘占用、免翻墙高速直连 Google ACK 仓库；
  - 首次全编约 12~18 分钟，命中 `ccache` 后增量修改 DTS/单驱动仅需 **2~5 分钟**；
  - 本机（`D:\pchm30-gki-6.12`）专注负责：**代码/DTS 编辑 + ADB 真机快照 + `fastboot boot` 刷入与 `pstore` 崩溃排错**，效率最高。

---

## 工作区文件
- `scripts/stage0_collect_device_snapshot.ps1` — Stage 0 真机只读硬件快照采集脚本
- `kernel/pchm30_612_gki.fragment` — SM6125 + PCHM30 GKI 6.12 内置核心配置片段
- `kernel/dts/sm6125-oppo-pchm30.dts` — Linux 6.12 主线 PCHM30 (`19021`) 初始 DTS
- `scripts/stage1_stage_pchm30_612.py` — CI 自动挂载 DTS、片段并导出 `sm6125.dtsi` 节点清单
- `scripts/stage1_verify_612_gates.py` — Stage 1 自动化门禁校验与 manifest 生成
- `.github/workflows/pchm30-gki-612-stage1.yml` — 云端 GKI 6.12 双路验证编译流水线

---

## 分阶段推进路线（Stage 0 → Stage 5）
1. **Stage 0（本机连手机，立刻可执行）**：运行 `.\scripts\stage0_collect_device_snapshot.ps1`，采集真实 `ramoops` 基址、`simple-framebuffer` 地址、精确屏幕/触控 IC/存储类型。
2. **Stage 1（云端 CI，立刻可执行）**：把本目录 5 个文件推到新分支 `pchm30-gki-612-stage1` 跑通首轮 **6.12.x `Image.gz` + `sm6125-oppo-pchm30.dtb`** 绿灯编译。
3. **Stage 2（裸机点亮 `simple-framebuffer` + ADB Shell）**：用 Stage 0 真实地址补齐 `sm6125-oppo-pchm30.dts` 的 `ramoops`、`simple-framebuffer`、PM6125 regulators、`sdhc`/`ufs`、`usb_1`，`fastboot boot` 实机拿到 **`6.12.x` ADB Shell**。
4. **Stage 3（主线显示 + Mesa Turnip GPU + TDDI 触控）**：参照 `googlebook-nabu` 与 `sm6125-mainline`，移植 PCHM30 DSI panel、Novatek `NT36525B` / Ilitek `ILI9881H` 主线触控驱动，并编译 Android 版 **Mesa Turnip (Adreno 610)** + `minigbm`。
5. **Stage 4（开源 Wi-Fi + 音频 + 充电 + Cuttlefish 开源 HAL 集成）**：启用主线 `ath10k_snoc`（WCN3990/3950）+ SMB5 充电 + 主线音频，替换 A17 开源 HAL APEX。
6. **Stage 5（KSU/BakaSU + SUSFS + LTO/BTF 正式发布）**：恢复 `LTO_CLANG_THIN` + `DEBUG_INFO_BTF`，接入 GKI 6.12 官方 KSU LKM。
