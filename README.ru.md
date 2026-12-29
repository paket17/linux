# Xiaomi Pad 6 (`pipa`) — Linux `v7.4` и Ubuntu 26.04

[English](README.md) | **Русский**

Готовое **ядро Linux `v7.4`** и автоматический пайплайн сборки **Ubuntu 26.04 LTS (ARM64, минимальный GNOME)** для **Xiaomi Pad 6 (`pipa`)**.

Идея простая: прошил один раз — и сразу получил рабочий Linux на планшете «из коробки», без ручной возни с драйверами.

## Что работает сразу
- Экран (`2880×1800 @ 120 Гц`, альбомная ориентация по умолчанию)
- Тачскрин и стилус
- Клавиатура-чехол и тачпад
- Звук (4 динамика, работает сразу)
- Wi-Fi и интернет (с запросом пароля)
- Bluetooth
- Быстрая зарядка (27 Вт PD)
- Автоповорот и датчик света (**и с клавиатурой, и без неё**)
- Firefox (обычный `.deb`, без Snap)

## Как собрать
### Вариант 1: GitHub Actions (самый простой)
1. Сделайте форк репозитория.
2. Откройте вкладку **Actions**.
3. Запустите **Build Xiaomi Pad 6 (pipa) Kernel v7.4**.
4. Запустите **Build Ubuntu 26.04 LTS ARM64 (pipa v7.4)** и укажите ID запуска сборки ядра.
5. Скачайте готовые файлы:
   - `boot-ubuntu-v7.4.img`
   - `ubuntu-26.04-pipa-root.simg.gz`

### Вариант 2: Локально (WSL2 или Linux-ПК)
1. Установите нужные утилиты:
   ```bash
   sudo apt-get update && sudo apt-get install -y \
     qemu-user-static binfmt-support e2fsprogs dosfstools \
     android-sdk-libsparse-utils pigz python3 curl wget unzip git rsync kmod
   sudo update-binfmts --enable qemu-aarch64
   ```
2. Соберите ядро по шагам из `.github/workflows/build-pipa-v7.4.yml`.
3. Выполните шаги из `.github/workflows/build-ubuntu-pipa.yml`, задав `GITHUB_WORKSPACE` на вашу папку сборки.

*(Во время сборки используется `qemu-aarch64-static`, чтобы настраивать ARM64-образ на обычном ПК. Перед упаковкой он удаляется — на планшете система работает нативно.)*

## Как установить
Сначала распакуйте образ на ПК:
```bash
gunzip ubuntu-26.04-pipa-root.simg.gz
```

Загрузчик планшета должен быть разблокирован. Для Ubuntu нужен раздел с именем `linux`.

### Вариант А: только Linux
1. Создайте раздел `linux` на весь доступный объём пользовательской памяти (вместо Android `userdata`).
2. Переведите планшет в **fastboot** (`Питание + Громкость вниз`).
3. Прошейте образы:
   ```bash
   fastboot flash boot_a boot-ubuntu-v7.4.img
   fastboot flash linux ubuntu-26.04-pipa-root.simg
   fastboot --set-active=a
   fastboot reboot
   ```

### Вариант Б: Dual-boot (Linux + Android)
1. Оставьте Android на **slot `b`** (`boot_b`, `dtbo_b`, `vendor_boot_b`, `super`).
2. Разделите память на два раздела:
   - `userdata` (`sda34`) — под Android
   - `linux` (`sda35`) — под Ubuntu (сама система занимает всего **~4 ГБ**, так что для старта хватает `20–40 ГБ`; при первом запуске образ сам расширится на весь раздел)
   > Переразметка `userdata` стирает пользовательские данные Android. Сначала сохраните важное.
3. Переведите планшет в **fastboot** (`Питание + Громкость вниз`) и прошейте **slot `a`**:
   ```bash
   fastboot flash boot_a boot-ubuntu-v7.4.img
   fastboot flash linux ubuntu-26.04-pipa-root.simg
   fastboot --set-active=a
   fastboot reboot
   ```

### Важно: `fastboot` может подвиснуть после прошивки
Иногда после записи большого образа `linux` `fastboot` зависает (или пишет `???????????? fastboot`). Это не страшно — образ уже записался.
1. Зажмите **Питание + Громкость вниз** на ~10 секунд, чтобы вручную перезагрузить планшет обратно в `fastboot`.
2. Завершите переключение слота и перезагрузку:
   ```bash
   fastboot --set-active=a
   fastboot reboot
   ```

## Первый вход
- **Логин:** `user`
- **Пароль:** `ubuntu`
- **Пароль `root`:** `ubuntu`

После первого входа лучше сменить пароли.

## Переключение между Linux и Android (Dual-boot)
> **Важно:** **не** используйте `qbootctl -s` из Linux на Xiaomi Pad 6 (`pipa`). Он может повредить атрибуты A/B-слотов / UFS-метаданные и запереть оба слота в `fastboot` (`Device Error`).

Используйте встроенную утилиту **`pipa-slot-switch`** (исходник: [`tools/pipa-slot-switch.c`](tools/pipa-slot-switch.c)). Она безопасно меняет местами `TYPE_GUID` всех A/B-пар на `/dev/sde` по базовому имени, обновляет флаги `AB_FLAG` на `sdb`/`sdc`/`sde` и переключает UFS `bBootLunEn` с проверкой обратным чтением — **ПК не нужен**:

- **Из Linux (slot `a` → Android slot `b`):**
  ```bash
  sudo pipa-slot-switch b && sudo reboot
  ```
- **Из Android (slot `b` → Linux slot `a`, с Magisk / root):**
  ```bash
  su -c "/data/adb/pipa-slot-switch a && reboot"
  ```
  *(Либо нажмите кнопку **Action** у модуля `pipa-switch-linux` в Magisk.)*
- **Из режима `fastboot` (запасной вариант с ПК):**
  - **Linux (slot `a`):** `fastboot --set-active=a && fastboot reboot`
  - **Android (slot `b`):** `fastboot --set-active=b && fastboot reboot`
  - **Recovery (slot `b`):** `fastboot --set-active=b && fastboot reboot recovery`

## Полезно знать
- После включения автоповорот запускается не мгновенно — ему нужно ~10–20 секунд на старт службы датчиков.
- Если с подключённой клавиатурой тапнуть по полю ввода пальцем, GNOME может на секунду показать экранную клавиатуру — после нажатия любой физической клавиши она прячется.
- При использовании dual-boot не перезаписывайте `boot_a` и `linux` во время обновлений Android.

## Благодарности
Поддержка железа основана на [`pipa-mainline/linux`](https://github.com/pipa-mainline/linux), адаптирована под mainline Linux `v7.4` и Ubuntu 26.04.
