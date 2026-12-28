# Xiaomi Pad 6 (`pipa`) — Linux v7.4 Kernel Bundle

Clean, reproducible overlay and zero-fuzz patchset targeting **upstream mainline Linux `v7.4`** for the Xiaomi Pad 6 (`sm8250-xiaomi-pipa`).

## Layout

- `pipa-overlay/` — New device-specific files copied on top of upstream Linux `v7.4` (DTS, `sm8250.config`, Novatek NT36532 panel, NT36523 touchscreen, Nanosic 803 keyboard, AW88261 amp, BQ25970 / NU1665 / PM8150B / QCOM FG power drivers).
- `pipa-diffs/` — Minimal, strict unified diffs applied cleanly with `git apply` (zero fuzz) against upstream Linux `v7.4`.
- `.github/workflows/build-pipa-v7.4.yml` — GitHub Actions workflow that fetches upstream `v7.4`, applies the overlay + diffs strictly, runs a fast driver/DTB pre-check, builds `Image.gz`, `modules`, and `sm8250-xiaomi-pipa.dtb`, and uploads artifacts.

## What Was Dropped in Favor of Upstream `v7.4`

- `include/drm/drm_mipi_dsi.h` & `drivers/gpu/drm/msm/dsi/dsi_host.c` — upstream `v7.4` natively supports `MIPI_DSI_MODE_DSC_ALL_SLICES_IN_PKT`, used directly by `panel-novatek-nt36532.c`.
- `drivers/media/i2c/ov13b10.c` regulator patches — upstream `v7.4` natively manages `dovdd`, `avdd`, and `dvdd` via `devm_regulator_bulk_get()`; only `of_match_table` remains in `pipa-diffs/`.
- `drivers/pinctrl/qcom/pinctrl-lpass-lpi.c` clock retry patch — upstream `v7.4` migrated clocks to `pm_clk` / runtime PM.
- Full `sound/soc/qcom/sm8250.c` overlay — replaced with a minimal diff preserving upstream `v7.4` improvements (`qcom_snd_sdw_shutdown`, RX volume limiting, `devm_kzalloc_obj`).

## Credits

Hardware support derived from [`pipa-mainline/linux`](https://github.com/pipa-mainline/linux) (`pipa/6.18.28`), rebased cleanly onto mainline Linux `v7.4`.
