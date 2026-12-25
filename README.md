# ios-poplar

**Apple's iOS 16 running on a Sony Xperia XZ1.**

This is a port of [dipa-studio/ios-sweet](https://github.com/dipa-studio/ios-sweet) (Apple's open-source XNU kernel, xnu-8796, on a Redmi Note 10 Pro) to the Sony **Xperia XZ1** (`poplar`, Qualcomm **MSM8998** / Snapdragon 835), by way of [MakrSas/ios-topaz](https://github.com/MakrSas/ios-topaz) and [NWylynko/ios-flame](https://github.com/NWylynko/ios-flame). On top of it runs the **iOS 16.7.16 (20H392) userland of the iPhone X**: launchd, the system daemons, backboardd and SpringBoard.

As of **2026-12-25** the phone boots to the **iOS home screen** on its four Gold cores, with **touch, buttons, Wi-Fi, USB networking, charging and brightness**. The Adreno 540 draws the interface through Mesa freedreno, and a **Metal** driver runs Maps and Safari on the GPU. YouTube plays, with quiet sound from **both speakers**.

> **Experimental bring-up, not a usable phone OS.** Installing it **erases everything in `userdata`**, Android's apps and files included. Apple's security model is mostly switched off, so don't put personal accounts or data on it. The kernel is started from RAM with `fastboot boot`; nothing is written to the boot partitions. Back up your phone first: the `TA`, `persist` and modem partitions are unique to each unit.

> **Thanks to HakiOS.** The Metal driver, the AIR shader compiler, the OpenGL ES layer and the audio plug-in here started from HakiOS / [HackiOS](https://github.com/oosexgang/hackios-xnu-kernel). See [Credits](#credits).

## What works

| Area | State |
| --- | --- |
| Boot | Sony's bootloader → `fastboot boot` of our shim → XNU → iOS |
| CPU | The four Kryo 280 Gold cores (MPIDR `0x100`–`0x103`), 16K pages, 300 MHz to 2.36 GHz with thermal limits. The Silver cores are parked ([why](#why-only-the-gold-cores)) |
| Storage | UFS host driver; the iOS root is a journaled HFS+ volume in `userdata`, read/write |
| Display | 1080×1920 command-mode panel through MDP5. iOS sees 1125×2001, an iPhone X's width in the panel's own shape, scaled to fit. Pictures are sent in step with the panel's 60 Hz pulse, without tearing |
| GUI | Lock screen, home screen, wallpaper, Settings, Safari, Maps and other apps |
| GPU | Adreno 540: CoreAnimation's OpenGL ES renderer on Mesa freedreno, and a Metal device for Maps and WebKit. A hung GPU is reset and carries on |
| Touch and keys | Synaptics ClearPad touch, power and volume keys |
| Wi-Fi | WCN3990, 2.4 and 5 GHz, joins on boot. The firmware comes from the phone's own partitions |
| USB | Network link to a PC (`192.168.7.2`) with the live kernel log on UDP port 5140 |
| Battery | Gauge, charging and USB-PD at 5 V and 9 V |
| Brightness | Backlight control through PMI8998 |
| Clock | Time kept across reboots with the PMIC's real-time clock |
| Sound | iOS plays through both speakers: CoreAudio plug-in → audio DSP → SLIMbus → WCD9335 codec → SoundWire → two WSA881x amplifiers, behind a limiter for loudness and heat (`adsp=5`). Much quieter than Android for now |

## What does not work (yet)

- **Sound is quiet.** The amplifiers run at their lowest gain, because Android's speaker protection isn't there. Only the two speakers work: no headphones, earpiece or microphone.
- **No Bluetooth, cellular, camera, sensors, GPS or Secure Enclave.** `bluetoothd` and `fairplayd` keep relaunching.
- **Speed**: swiping the home screen draws roughly 10 to 20 pictures a second, held back by the CPU's share of drawing and not by the GPU. Safari video reaches about 53, and Maps is slow.
- **Only 4 of 8 cores.**
- **Security is off**: permissive code signing and sandbox, no data protection.

## How poplar differs from topaz and flame

| | ios-topaz | ios-flame | **ios-poplar** |
| --- | --- | --- | --- |
| Phone | Redmi Note 12 4G | Pixel 4 | **Xperia XZ1** |
| SoC | SM6225, Snapdragon 685 | SM8150, Snapdragon 855 | **MSM8998, Snapdragon 835** |
| CPU | 4× A53 + 4× A73 class, ARMv8.0 | 4× A55 + 4× A76 class, ARMv8.2 | **4× A53 + 4× A73 class, ARMv8.0** |
| 16K pages | Gold only | All cores | **Gold only** |
| Panel | 1080×2400, video mode | 1080×2280, command mode | **1080×1920, command mode** |
| Splash framebuffer | `0x5c000000` | `0x9c400000` | **`0x9d400000`** |
| UFS host | `0x04804000` | `0x01d84000` | **`0x01da4000`** |
| Touch | FocalTech FT5452 | STMicro FTS | **Synaptics ClearPad, RMI4 over I²C** |
| USB | `0x04e00000` | `0x0a600000` | **`0x0a800000`** |

### Why only the Gold cores

iOS uses 16K memory pages on every CPU, and the Silver cores can't translate them. The bootloader starts on a Silver core, so the shim wakes a Gold one, parks the first and starts XNU from there. Using all eight needs a 4K-page XNU, which is a later experiment.

The cores are also ARMv8.0, while the iPhone X userland uses newer atomic instructions. The kernel is built for Cortex-A53 and emulates those when apps use them.

## How it boots

```
Sony bootloader (unlocked)
  -> fastboot boot                     (RAM only)
     -> shim on a Silver core: screen, log, wakes Gold CPU 0x100, parks
        -> shim on Gold: GIC setup, unpacks the payload
           -> XNU + Apple Device Tree + boot-args + /poplar files
              -> UFS driver -> HFS+ root in userdata
                 -> launchd -> backboardd + SpringBoard
                    -> Mesa and Metal from /poplar
```

## Repository

| Path | What |
| --- | --- |
| `shim/` | Bare-metal boot shim: screen, log, Gold hand-off, GIC setup, payload loader |
| `xnu/patches/` | XNU patch series, applied in order by CI: sweet's `0001`–`0079`, topaz's `0080`–`0083`, poplar's `0084` and up |
| `userland/gpu/` | OpenGL ES layer for CoreAnimation, Metal driver, injected fixes, GPU tests |
| `userland/mesa/` | Mesa patches, the libdrm stand-in and the AIR (Metal shader) compiler |
| `userland/audio/` | CoreAudio plug-in that plays through `/dev/poplar-audio` |
| `tools/mkadt.py` | Apple Device Tree for poplar, with the iPhone X identity |
| `tools/mkpayload.py`, `tools/pack_bootimg.py` | Pack the kernel, device tree and files into a boot image |
| `tools/mkiosroot.sh`, `tools/sweet-root-tweaks.py` | Build and adjust the iOS root image |
| `tools/step0-collect.ps1` | Back up the phone's unique partitions and collect its hardware description |
| `tools/poplar-usbnet.ps1`, `tools/poplar-log-pull.ps1` | Read the kernel log live over USB, or from storage in TWRP |
| `.github/workflows/` | CI builds: kernel, Mesa and Metal, iOS root |
| [`NOTES.md`](NOTES.md) | Hardware notes: memory map, display, touch, Wi-Fi, charging, CPU clocks |

## Not in git: what you need to get yourself

These are Apple's, Sony's or Qualcomm's, or belong to one phone, so they can't be shared here.

- **The phone**: an Xperia XZ1 (`poplar`) with an **unlocked bootloader**. Only the KDDI SOV36 has been tested. The XZ1 Compact (`lilac`) and XZ Premium (`maple`) are not supported.
- **TWRP** or a rooted Android, for the backup and for reading logs.
- **Your own backup**: `backup/`, plus the boot image unpacked into `stock/`. Keep these private, because they hold DRM keys and radio calibration for your phone.
- **The iOS root**: made from Apple's iPhone X (`iPhone10,3`) 16.7.16 IPSW.
- **The iPhone X device tree**: `DeviceTree.d22ap.im4p` from the same IPSW, decompressed to `research/ipsw-x/d22ap.adt`.
- **Tools**: `fastboot`, Python 3 with the `lz4` module and, on Linux or WSL, `aarch64-linux-gnu-gcc`. The kernel and Mesa need a Mac, or the CI workflows here.

## Run it

**Flashing `userdata` erases everything on the phone's internal storage.**

**1. Back up the phone** (Windows, phone in TWRP). The script also unpacks the boot image into `stock/`:

```powershell
powershell -ExecutionPolicy Bypass -File .\tools\step0-collect.ps1
```

**2. Build the kernel and the GPU userland** in your fork, then download the results:

```sh
gh workflow run xnu.yml -R YOU/ios-poplar
gh workflow run mesa.yml -R YOU/ios-poplar -f runner=macos-15
gh run download XNU_RUN_ID  -R YOU/ios-poplar -n xnu-kernel -D build
gh run download MESA_RUN_ID -R YOU/ios-poplar -n poplar-mesa-ios -D build
```

**3. Build the iOS root** on Linux, with `apfs-fuse` and `hfsprogs`:

```sh
sudo bash tools/mkiosroot.sh OS.dmg SystemOS.dmg AppOS.dmg ios16-root.img 16G
sudo mkdir -p /mnt/iosroot
sudo mount -t hfsplus -o loop,force ios16-root.img /mnt/iosroot
sudo python3 tools/sweet-root-tweaks.py /mnt/iosroot
sudo umount /mnt/iosroot
img2simg ios16-root.img ios16-root.simg
```

**4. Pack the boot image.** The payload goes in as the ramdisk, compressed so that it fits. If the downloads landed in subfolders of `build/`, adjust the paths:

```sh
python3 tools/mkadt.py build/poplar.adt
python3 tools/mkpayload.py build/kernel.development.sweet build/poplar.adt build/payload.bin \
    --stage build/poplar-stage9c.tar \
    --cmdline 'debug=0xc serial=3 cpus=4 -noprogress rd=ufsroot0 unentitled_ios_sim_launch=1 ignition_level=1 wdt_test=no_user_checkin ufsrw=1 launchd_unsecure_cache=1 wdt=-1 ufslogsecs=1 sweetfb_noconsole=1 metal=1 metal_webgl=1 metal_align=1 poplar_inject=/poplar/lib/libpoplar-inject.dylib,backboardd,containermanagerd,PosterBoard,mediaserverd,MediaRemoteUI,com.apple.WebKit.GPU,com.apple.WebKit.WebContent'
python3 tools/compress-stage-payload.py build/payload.bin build/payload-lz4.bin
EMBED_PAYLOAD=0 bash shim/build.sh "$PWD/build/payload-lz4.bin" "$PWD/build/poplar-boot.img"
```

**5. Flash the root once, then boot:**

```sh
fastboot flash userdata ios16-root.simg
fastboot boot build/poplar-boot.img
```

The phone goes back to its normal boot image at the next restart, so run the last command each time you want iOS.

| Boot-arg | Effect |
| --- | --- |
| `cpus=4` | All four Gold cores |
| `rd=ufsroot0 ufsrw=1` | Root in `userdata`, writable |
| `metal=1`, `metal_webgl=1`, `metal_align=1` | Metal device, its use by WebKit, and the surface alignment the GPU needs |
| `poplar_inject=LIB,NAMES` | Processes that load our fixes |
| `sweetfb_noconsole=1` | Stop drawing kernel text once iOS shows its first frame |
| `adsp=5` | iOS's sound to the speakers. Off by default; `1` to `4` are the earlier test steps, and `4` plays test tones |

Keep the whole line under 600 bytes: the shim has no room for more.

To watch the kernel log live over USB on Windows:

```powershell
powershell -ExecutionPolicy Bypass -File .\tools\poplar-usbnet.ps1 -Out logs\xnu-usb.txt
```

## Roadmap

1. **Speaker**: ~~start the audio DSP~~, ~~stream silence~~, ~~reach the codec~~, ~~quiet test tones~~, ~~iOS's own sound through a limiter~~, then raise the loudness step by step towards Android's.
2. **Display**: ~~iOS in the panel's own shape~~, ~~the GPU does the scaling~~, ~~pictures in step with the panel~~.
3. **Speed**: ~~CPU clock limited by temperature~~, ~~fewer flushes in the middle of a picture~~, ~~measure where a draw's time goes~~, then cheaper checks for changed surfaces, less CPU work for each change of drawing target, and CoreAnimation on Metal.
4. **All eight cores**: an XNU with 4K pages, as an experiment.

## Credits

Based on [dipa-studio/ios-sweet](https://github.com/dipa-studio/ios-sweet), which put XNU on a Qualcomm phone with the iPhone X userland, on [MakrSas/ios-topaz](https://github.com/MakrSas/ios-topaz) for ARMv8.0 and the Gold hand-off, and on [NWylynko/ios-flame](https://github.com/NWylynko/ios-flame) for command-mode panels, WI-FI reference. The [HackiOS porting guide](https://hackiosx.dev/porting) shows the way through it all.

The Metal driver and the AIR compiler come from HakiOS (MIT; see the `ORIGIN` and `LICENSE` files in [`userland/gpu/metal`](userland/gpu/metal) and [`userland/mesa/air`](userland/mesa/air)). The audio plug-in is adapted from HackiOS and ios-topaz (MIT).

Also built on Apple's open-source releases, [Mesa](https://mesa3d.org), [blacktop/darwin-xnu-build](https://github.com/blacktop/darwin-xnu-build), and the Sony kernel sources kept by [whatawurst](https://github.com/whatawurst/android_kernel_sony_msm8998).

This repository's own code is under the [MIT licence](LICENSE); the patches to XNU and Mesa change code that keeps its own licence. iOS itself is Apple's and is not distributed here.
