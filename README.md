# Xiaomi Pad 6 (`pipa`) — Linux `v7.4` & Ubuntu 26.04

**English** | [Русский](README.ru.md)

A ready-to-use **Linux `v7.4` kernel** and an automated **Ubuntu 26.04 LTS (ARM64, minimal GNOME)** image build pipeline for the **Xiaomi Pad 6 (`pipa`)**.

The goal is simple: flash once and get a working Linux tablet right out of the box, without spending hours fixing drivers by hand.

## What Works Out of the Box
- Screen (`2880×1800 @ 120Hz`, landscape by default)
- Touchscreen & stylus
- Keyboard cover & touchpad
- Speakers (4 speakers, sound works immediately)
- Wi-Fi & DNS (with password prompt)
- Bluetooth
- Fast charging (27W PD)
- Auto-rotation & ambient light sensor (works **both with and without** the keyboard cover)
- Firefox (installed as a normal `.deb`, no Snap)

## How to Build
### Option 1: GitHub Actions (easiest)
1. Fork this repository.
2. Go to the **Actions** tab.
3. Run **Build Xiaomi Pad 6 (pipa) Kernel v7.4**.
4. Run **Build Ubuntu 26.04 LTS ARM64 (pipa v7.4)** and pass the kernel run ID.
5. Download the finished files:
   - `boot-ubuntu-v7.4.img`
   - `ubuntu-26.04-pipa-root.simg.gz`

### Option 2: Locally (WSL2 or Linux PC)
1. Install the required tools:
   ```bash
   sudo apt-get update && sudo apt-get install -y \
     qemu-user-static binfmt-support e2fsprogs dosfstools \
     android-sdk-libsparse-utils pigz python3 curl wget unzip git rsync kmod
   sudo update-binfmts --enable qemu-aarch64
   ```
2. Build the kernel using `.github/workflows/build-pipa-v7.4.yml` (or your local kernel tree).
3. Run the steps from `.github/workflows/build-ubuntu-pipa.yml` with `GITHUB_WORKSPACE` set to your build folder.

*(During the build, `qemu-aarch64-static` is used only to set up the ARM64 image on a regular PC. It is removed before packaging — the tablet runs native ARM64.)*

## How to Install
First, unpack the rootfs image on your PC:
```bash
gunzip ubuntu-26.04-pipa-root.simg.gz
```

The bootloader must be unlocked. Your tablet needs a partition named `linux` for Ubuntu.

### Option A: Linux Only
1. Create a `linux` partition using the full available user storage (instead of Android's `userdata`).
2. Reboot the tablet into **fastboot** (`Power + Volume Down`).
3. Flash the images:
   ```bash
   fastboot flash boot_a boot-ubuntu-v7.4.img
   fastboot flash linux ubuntu-26.04-pipa-root.simg
   fastboot --set-active=a
   fastboot reboot
   ```

### Option B: Dual-Boot (Linux + Android)
1. Keep Android on **slot `b`** (`boot_b`, `dtbo_b`, `vendor_boot_b`, `super`).
2. Split user storage into two partitions:
   - `userdata` (`sda34`) — for Android
   - `linux` (`sda35`) — for Ubuntu (the OS itself uses only **~4 GB**, so `20–40 GB` is a good starting size; it auto-expands to the full partition on first boot)
   > Repartitioning `userdata` erases Android user data. Back up anything important first.
3. Reboot the tablet into **fastboot** (`Power + Volume Down`) and flash **slot `a`**:
   ```bash
   fastboot flash boot_a boot-ubuntu-v7.4.img
   fastboot flash linux ubuntu-26.04-pipa-root.simg
   fastboot --set-active=a
   fastboot reboot
   ```

### Important: `fastboot` May Freeze After Flashing
Sometimes after sending the large `linux` image, `fastboot` hangs (or shows `???????????? fastboot`). Don't worry — the image is already written.
1. Hold **Power + Volume Down** for ~10 seconds to force-reboot back into `fastboot`.
2. Finish switching the slot and reboot:
   ```bash
   fastboot --set-active=a
   fastboot reboot
   ```

## First Login
- **Username:** `user`
- **Password:** `ubuntu`
- **Root password:** `ubuntu`

Change your passwords after the first login.

## Switching Between Linux and Android (Dual-Boot)
> **Warning:** Do **not** use `qbootctl -s` from Linux on Xiaomi Pad 6 (`pipa`). It can corrupt A/B slot attributes / UFS metadata and trap both slots in `fastboot` (`Device Error`).

Use the included **`pipa-slot-switch`** tool (source: [`tools/pipa-slot-switch.c`](tools/pipa-slot-switch.c)). It safely swaps A/B `TYPE_GUID`s by base name on `/dev/sde`, updates `AB_FLAG`s on `sdb`/`sdc`/`sde`, and switches UFS `bBootLunEn` with read-back verification — **no PC required**:

- **From Linux (slot `a` → Android slot `b`):**
  ```bash
  sudo pipa-slot-switch b && sudo reboot
  ```
- **From Android (slot `b` → Linux slot `a`, with Magisk / root):**
  ```bash
  su -c "/data/adb/pipa-slot-switch a && reboot"
  ```
  *(Or tap the **Action** button on the `pipa-switch-linux` module in Magisk.)*
- **From `fastboot` (PC fallback):**
  - **Linux (slot `a`):** `fastboot --set-active=a && fastboot reboot`
  - **Android (slot `b`):** `fastboot --set-active=b && fastboot reboot`
  - **Recovery (slot `b`):** `fastboot --set-active=b && fastboot reboot recovery`

## Good to Know
- Auto-rotation takes ~10–20 seconds to become active after boot while the sensor service starts.
- If you have the keyboard cover attached and tap a text box with your finger, GNOME may briefly show the on-screen keyboard until you press a physical key.
- In dual-boot, keep an eye on Android updates — do not overwrite `boot_a` or `linux`.

## Credits
Based on hardware support from [`pipa-mainline/linux`](https://github.com/pipa-mainline/linux), updated and packaged for mainline Linux `v7.4` and Ubuntu 26.04.
