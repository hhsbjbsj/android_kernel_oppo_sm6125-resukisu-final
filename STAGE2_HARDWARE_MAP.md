# PCHM30 (OPPO A11x, Board 19021 / PCB 40) — Live Hardware & DT Truth Map

Extracted directly from the live running device (`5b6c7899`, `/sys/firmware/devicetree/base`, `/proc/devinfo`, `/proc/iomem`, `/vendor/etc/fstab.qcom`).

## 1. Bootloader & Memory Contract
| Property / Region | Live Verified Value | Notes |
| :--- | :--- | :--- |
| `qcom,msm-id` | `<394 0x10000>` | SM6125 rev 1.0 (`394 65536`) |
| `qcom,board-id` | `<34 0>` | Trinket IDP |
| `oppo,dtsi_no` | `<19021>` | PCHM30 |
| `pstore / ramoops` | `0x62000000` (size `0x400000`, 4 MiB) | `record=0x40000`, `console=0x40000`, `ftrace=0x40000`, `pmsg=0x200000` |
| `cont_splash_region` | `0x5c000000` (size `0xf00000`, 15 MiB) | `simple-framebuffer` (`720x1600`, `a8r8g8b8`) |
| `kboot_uboot_logmem` | `0x62500000` (size `0x100000`, 1 MiB) | `no-map` |
| Early UART | `msm_geni_serial@4a90000` (`ttyMSM0,115200n8`) | `serial0` |

## 2. Core Boot Storage, USB, and Partitions
- **Storage**: SKhynix UFS (`H9HQ16AFAMMDAR`), `ufshc@4804000` + `ufsphy_mem@4807000` (`qcom,ufs-phy-qmp-v3-660`).
- **USB**: `ssusb@4e00000` (`dwc3@4e00000`) + `qusb@1613000` (`qcom,qusb2phy`).
- **Partitions**: Single `boot` (`/dev/block/sde11`) + `dtbo` (no `vendor_boot`, no A/B slots).
- **Filesystems**: `/system` = **`erofs`**, `/vendor` & `/metadata` & `/data` = **`ext4`**, `/vendor/firmware_mnt` & `/vendor/bt_firmware` = **`vfat`**.
  - ⚠️ Note for Stage 2: `/vendor/etc/fstab.qcom` currently passes OPPO custom ext4 mount options (`async_discard,defrag=on`) on `/data`; mainline 6.12 ext4 will reject unknown mount flags unless stripped in init/fstab or tolerated.

## 3. PMICs, Power & Charging
- **`pm6125@0`** (SPMI `1c40000`): power-on (`@800`), GPIOs (`@c000`), RTC (`@6000`), VADC (`@3100`), ADC-TM5 (`@3400`/`@3500`), temp-alarm (`@2400`).
- **`pmi632@2` / `pmi632@3`**: SMB5 charger, QG fuel gauge, VADC (`bat_therm`, `vbat_sns`, `usb_in_v`), `qpnp-lcdb@ec00` (`lcdb_bst`, `lcdb_ldo`, `lcdb_ncp`), `tri-led@d000`, `vibrator@5700`, `flash-led@d300`.
- **Battery**: `3998380_OPPO_Brondon_SDI_5000mA` (`4.4V NON_VOOC`).

## 4. Display & TDDI Touch (Stage 3)
- **Panel**: BOE `NT36525B` video mode (`dsi_oppo19021_nt36525b_boe_vid_display`)
  - Resolution: `720 x 1600 @ 60 Hz`
  - H timings: `HFP=36 (0x24)`, `HBP=44 (0x2c)`, `HPW=4 (0x4)`
  - V timings: `VFP=10 (0xa)`, `VBP=254 (0xfe)`, `VPW=2 (0x2)`
  - Backlight IC: `aw9962` + `pmi632@3/qpnp-lcdb@ec00`
- **Touchscreen**: `novatek,nf_nt36525b` on **`spi@4a88000`** (`cs = 2`, `spi-max-frequency = 15 MHz`)
  - `irq-gpio = TLMM 88 (0x58)`
  - `reset-gpio = TLMM 87 (0x57)`
  - Firmware: `tp/19021/FW_NF_NT36525B_BOE.bin`

## 5. Connectivity, Audio & Peripherals (Stage 4)
- **WLAN / BT**: **WCN3990** (`icnss@c800000` → mainline **`ath10k_snoc`**; `bt_wcn3990` / `slim@a340000`).
- **Type-C Audio Mux**: **`fsa4480@43`** on `i2c@4a84000` (natively supported in 6.12 `CONFIG_TYPEC_MUX_FSA4480`).
- **Audio PAs**: `aw87339_rcv@58` (`i2c@4a84000`, rst GPIO `113`), `aw87339_spk@59` (`i2c@4c88000`, rst GPIO `114`), `sia81xx@L`/`@R`.
- **ALS/PS**: SensorTek `stk33502`.
