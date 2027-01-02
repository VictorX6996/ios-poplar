# ios-poplar

**English** | [Tiếng Việt](README.vi.md)

**Apple's iOS 16 running on a Sony Xperia XZ1.**

> **Project status: on hold since 2 January 2027 because my friend borrowed the phone and I no longer have the device to test on.** No further work is planned for now. The code and the install guide stay here. The newest commit that changes the system, `a09531b` (Stage 10C.88), builds but has not been tested on a phone; the last one tested is `c59b461` (Stage 10C.87).

This is a port of [dipa-studio/ios-sweet](https://github.com/dipa-studio/ios-sweet) (Apple's open-source XNU kernel, xnu-8796, on a Redmi Note 10 Pro) to the Sony **Xperia XZ1** (`poplar`, Qualcomm **MSM8998** / Snapdragon 835), by way of [MakrSas/ios-topaz](https://github.com/MakrSas/ios-topaz) and [NWylynko/ios-flame](https://github.com/NWylynko/ios-flame). On top of it runs the **iOS 16.7.16 (20H392) userland of the iPhone X**: launchd, the system daemons, backboardd and SpringBoard.

As of **2026-12-31** the phone boots to the **iOS home screen** on its four Gold cores, with **touch, buttons, Wi-Fi, USB networking, charging and brightness**. The Adreno 540 draws the interface through Mesa freedreno, with our **Metal** driver or with OpenGL ES, and Maps and Safari use Metal too. YouTube, Facebook and TikTok play video, with sound from **both speakers**.

**Want to try it?** Go to [Easy install](#easy-install-windows): a Windows PC is enough, and GitHub does the building.

> **Experimental bring-up, not a usable phone OS.** Installing it **erases everything in `userdata`**, Android's apps and files included. Apple's security model is mostly switched off, so don't put personal accounts or data on it. The kernel is started from RAM with `fastboot boot`; nothing is written to the boot partitions. Back up your phone first: the `TA`, `persist` and modem partitions are unique to each unit.

> **Thanks to HakiOS.** The Metal driver, the AIR shader compiler, the OpenGL ES layer and the audio plug-in here started from HakiOS / [HackiOS](https://github.com/oosexgang/hackios-xnu-kernel). See [Credits](#credits).

## What works

| Area | State |
| --- | --- |
| Boot | Sony's bootloader → `fastboot boot` of our shim → XNU → iOS |
| CPU | The four Kryo 280 Gold cores (MPIDR `0x100`–`0x103`), 16K pages, 300 MHz to 2.36 GHz with thermal limits. The Silver cores are parked ([why](#why-only-the-gold-cores)) |
| Storage | UFS host driver; the iOS root is a journaled HFS+ volume in `userdata`, read/write. It grows by itself to 48 GB |
| Display | 1080×1920 command-mode panel through MDP5. iOS sees 1125×2001, an iPhone X's width in the panel's own shape, scaled to fit. Pictures are sent in step with the panel's 60 Hz pulse, without tearing |
| GUI | Lock screen, home screen, wallpaper, Settings, Safari, Maps and other apps |
| GPU | Adreno 540 on Mesa freedreno. CoreAnimation draws the whole screen with our Metal driver or with OpenGL ES; with `metal_ca=1` the two take turns at each start, and OpenGL takes over if the Metal start crashes. Metal is the faster of the two. Maps, Weather and WebKit have a Metal device as well. A hung GPU is reset and carries on |
| Touch and keys | Synaptics ClearPad touch, power and volume keys |
| Wi-Fi | WCN3990, 2.4 and 5 GHz, joins on boot. The firmware comes from the phone's own partitions |
| USB | Network link to a PC (`192.168.7.2`) with the live kernel log on UDP port 5140 |
| Battery | Gauge, charging and USB-PD at 5 V and 9 V. With the screen off, touch, sound and Wi-Fi go to rest |
| Brightness | Backlight control through PMI8998 |
| Clock | Time kept across reboots with the PMIC's real-time clock |
| Sound | iOS plays through both speakers: CoreAudio plug-in → audio DSP → SLIMbus → WCD9335 codec → SoundWire → two WSA881x amplifiers, (`adsp=5`). It uses Sony's own equalizer settings for each speaker and the same 12 dB boost as Android, with a limiter against distortion and overload. The volume buttons follow Android's volume curve, and the sound is turned down if an amplifier gets hot. It is ready before the lock screen appears |
| Video | The phone's own video chip (Venus) decodes **H.264 and HEVC** for iOS, up to 1080p, so the CPU no longer has to. Apps get it through VideoToolbox, with a plug-in of ours (`-vid`). While a video of 30 pictures a second plays, the screen is drawn 30 times a second too, which saves power. **Making** H.264 with the chip, for screen recording and export, works too: **the screen can be recorded** and the recording is saved to Photos |
| Services | 14 background services that are of no use here are switched off at the start (`svc_off=0` brings them back) |
| Tweaks | Work through [ElleKit](https://github.com/tealbathingsuit/ellekit), in the home screen and in apps. Sileo with the Procursus packages also runs and fetches its sources, but the easy install below does not include it: its pack is made separately with `tools/mk-jb.py` |

## What does not work (yet)

- **Sound comes only from the speakers**: no headphones, earpiece or microphone. The tuning is Sony's, but Android's speaker protection, which measures the speakers while they play, isn't used here. A more careful power limit protects them instead, so loud music can get a little quieter after a while at full volume. On some boots the audio chip starts badly; the driver notices and restarts it, up to five times.
- **No Bluetooth, cellular, camera, sensors, GPS or Secure Enclave.** `bluetoothd` and `fairplayd` keep relaunching.
- **Speed**: with Metal the home screen and scrolling are mostly smooth, at about 48 pictures a second in heavy moments, but the first tap after a start still stutters, and folders open slowly. A video keeps `backboardd`, which draws the screen, at about 40% of a core in fullscreen, 52% in the small player and 60% for a 1080p video of 60 pictures a second. The change to and from fullscreen is a little late.
- **Heat and battery**: the phone gets warm in use. With the screen off it still takes about 2 W, as the cores never power down fully: about 5% of the battery in 15 minutes.
- **Small drawing faults**: many watch faces in the Watch app's gallery are solid magenta (Stage 10C.88 should fix this, not tested yet), and a folder's box can turn white for a moment.
- **Video chip**: it does one thing at a time. A second video, or a video that plays during a screen recording, is decoded by the CPU. VP9 always is.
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
| `xnu/patches/` | XNU patch series, applied in order by CI: sweet's `0001`–`0079`, topaz's `0080`–`0083`, poplar's `0084`–`0094`, one for each area |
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

## Easy install (Windows)

You need no Mac and no Linux: GitHub builds the kernel, the graphics libraries and the iOS image in your own copy of this repository, and your PC packs them together.

> **Read this first**
> - **Everything on the phone is erased**: apps, photos and files.
> - This is an experiment. You do it at your own risk.
> - Made for and tested on the **Xperia XZ1 (`poplar`)**, KDDI SOV36. The **XZ1 Compact (`lilac`)** and **XZ Premium (`maple`)** are **untested**: they have the same chip but other screens, so expect to have to change the code. The phone's storage is erased there too.

**What you need**

- The phone with its **bootloader already unlocked**, a USB cable and a Windows 10 or 11 PC with about **30 GB free**
- A free [GitHub](https://github.com) account
- A recovery for `poplar`, such as TWRP or OrangeFox, as an `.img` file

### 1. Install the tools

Open **PowerShell** and run:

```powershell
winget install Python.Python.3.13 Google.PlatformTools
```

Close PowerShell and open it again, then:

```powershell
python -m pip install lz4 zstandard ziglang
```

### 2. Copy the repository and start the builds

All of this is done in the browser, signed in to GitHub:

1. Open [this repository](https://github.com/VictorX6996/ios-poplar) and press **Fork**, then **Create fork**. You now have your own copy.
2. In your copy, open **Actions** and press the green button that enables workflows.
3. Start three builds. For each one, choose it in the list on the left, press **Run workflow**, then the green **Run workflow** button:

| Workflow | Settings |
| --- | --- |
| **xnu** | Leave everything as it is |
| **mesa** | Set *Runner label* to `macos-15` |
| **iOS 16 Root Image (poplar)** | None |

Wait until all three have a green tick. The kernel and the iOS image each took 10 to 15 minutes here; waiting for a free machine can take longer.

Meanwhile, download the code: on the first page of your copy press **Code → Download ZIP**. Then:

1. Right-click the downloaded `ios-poplar-main.zip` and choose **Extract All…**, then **Extract**.
2. Open the extracted folder until you see `README.md` and the `tools` folder.
3. Click the address bar of that window, type `powershell` and press Enter. Run all the commands below in the PowerShell window that opens.

### 3. Back up the phone

Turn the phone off, hold **Volume up** and plug in the USB cable: the light turns blue, which means **fastboot**. Start the recovery without installing it:

```powershell
fastboot devices
fastboot boot C:\path\to\recovery.img
```

When the recovery is up:

```powershell
powershell -ExecutionPolicy Bypass -File .\tools\step0-collect.ps1
```

This makes `backup\`, `dtb\` and `stock\`. **Copy `backup\` to another place too, and never share it**: it holds keys and radio calibration that exist only in your phone.

### 4. Download what GitHub built

On the **Actions** page open each finished build, scroll down to **Artifacts** and click the name to download it:

| Build | File | Extract into |
| --- | --- | --- |
| **xnu** | `xnu-kernel.zip` | `build` |
| **mesa** | `poplar-mesa-ios.zip` | `build` |
| **iOS 16 Root Image (poplar)** | `ios16-root-simg.zip`, over 5 GB | `ios16-root-simg` |

Then unzip them:

1. In the `ios-poplar-main` folder, next to `README.md`, make two new folders: `build` and `ios16-root-simg`.
2. Right-click each ZIP file, choose **Extract All…**, press **Browse…**, pick its folder from the table and press **Extract**.
3. Check that `build` holds `kernel.development.sweet` and `poplar-stage9c.tar`, and that `ios16-root-simg` holds files ending in `part-00`, `part-01` and so on. They must be directly in these folders, not in a folder inside them.

Then put the iOS image together, in the PowerShell window from step 2:

```powershell
python tools/unzstd_parts.py
```

This makes `ios16-root.simg`, about 12 GB. After that you can delete the three ZIP files.

The iOS image is Apple's, and files built in a public copy can be downloaded by others. So delete that build once you have it: on the **Actions** page, press **…** next to it, then **Delete workflow run**.

### 5. Make the boot image

First the iPhone X's hardware description, a small file from Apple's server:

```powershell
$ipsw = 'https://updates.cdn-apple.com/2025FallFCS/fullrestores/122-77006/1158E502-D76D-4226-AA06-ED5E30CD1111/iPhone10,3,iPhone10,6_16.7.16_20H392_Restore.ipsw'
python tools/remotezip.py $ipsw DeviceTree.d22ap.im4p research/ipsw-x
python tools/im4p.py research/ipsw-x/Firmware/all_flash/DeviceTree.d22ap.im4p research/ipsw-x/d22ap.adt
```

Then pack everything:

```powershell
$bootArgs = 'debug=0xc serial=3 cpus=4 -noprogress rd=ufsroot0 unentitled_ios_sim_launch=1 ignition_level=1 wdt_test=no_user_checkin ufsrw=1 launchd_unsecure_cache=1 wdt=-1 ufslogsecs=1 sweetfb_noconsole=1 metal=1 metal_webgl=1 metal_align=1 adsp=5 -vid metal_ca=1 poplar_inject=/poplar/lib/libpoplar-inject.dylib,backboardd,containermanagerd,PosterBoard,mediaserverd,MediaRemoteUI,com.apple.WebKit.GPU,com.apple.WebKit.WebContent'
$env:EMBED_PAYLOAD = '0'
python tools/mkadt.py build/poplar.adt
python tools/mkpayload.py build/kernel.development.sweet build/poplar.adt build/payload.bin --stage build/poplar-stage9c.tar --cmdline $bootArgs
python tools/compress-stage-payload.py build/payload.bin build/payload-lz4.bin
python shim/build.py build/payload-lz4.bin build/poplar-boot.img
```

The result is `build\poplar-boot.img`, about 30 MB.

### 6. Install iOS and start it

Put the phone in fastboot again (off, **Volume up**, USB). **The first command erases the phone's storage**; you only need it once:

```powershell
fastboot flash userdata ios16-root.simg
fastboot boot build/poplar-boot.img
```

**To start iOS again later**, only the last command is needed. The boot image lives in memory, so after a restart the phone goes back to its own system. Start with the **volume low**.

**To go back to Android**, choose *Format data* in the recovery and restart. Android starts as new; your old files are gone.

### If something goes wrong

| Problem | Try |
| --- | --- |
| `fastboot devices` shows nothing | Another cable or USB port, then the *Android Bootloader Interface* driver in Windows Update's optional updates |
| A build stays *queued* | Free machines are busy: wait. For Mesa, check that you chose `macos-15` as the runner |
| `No module named ...` | Run the `pip install` line from step 1 again |
| `stock/header.txt` or `stock/dtb` not found | Step 3 did not finish; run it again |
| The phone restarts by itself, or an app hangs | It happens. Start it again, and read the log as shown [below](#boot-arguments-and-logs) |

## Build the iOS root yourself

Instead of the `iosroot.yml` build, on Linux with `apfs-fuse`, `hfsprogs` and `img2simg`, and the three `.dmg` files from the IPSW:

```sh
bash tools/mkiosroot.sh OS.dmg SystemOS.dmg AppOS.dmg ios16-root.img 16G
sudo mkdir -p /mnt/iosroot
sudo mount -t hfsplus -o loop,force ios16-root.img /mnt/iosroot
sudo python3 tools/sweet-root-tweaks.py /mnt/iosroot
sudo umount /mnt/iosroot
img2simg ios16-root.img ios16-root.simg
```

Apple's, Sony's and Qualcomm's files, and those that belong to one phone (`backup/`, `stock/`, `dtb/`, `research/`), are not in this repository and must stay out of it.

## Boot arguments and logs

| Boot-arg | Effect |
| --- | --- |
| `cpus=4` | All four Gold cores |
| `rd=ufsroot0 ufsrw=1` | Root in `userdata`, writable |
| `metal=1`, `metal_webgl=1`, `metal_align=1` | Metal device, its use by WebKit, and the surface alignment the GPU needs |
| `metal_ca=1` | The whole screen is drawn by Metal at one start and by OpenGL at the next, in turns. Without it, always by OpenGL |
| `-vid` | Starts the video chip. Without it the CPU decodes video |
| `svc_off=0` | Brings back the 14 background services that are switched off |
| `poplar_inject=LIB,NAMES` | Processes that load our fixes |
| `sweetfb_noconsole=1` | Stop drawing kernel text once iOS shows its first frame |
| `adsp=5` | iOS's sound to the speakers. Off by default; `1` to `4` are the earlier test steps, and `4` plays test tones |

Keep the whole line under 600 bytes: the shim has no room for more.

To watch the kernel log live over USB on Windows (the first time in a PowerShell opened as administrator):

```powershell
powershell -ExecutionPolicy Bypass -File .\tools\poplar-usbnet.ps1 -Out logs\xnu-usb.txt
```

## Roadmap

The project is on hold. This is what was done, and what would come next.

1. **Speaker**: ~~start the audio DSP~~, ~~stream silence~~, ~~reach the codec~~, ~~quiet test tones~~, ~~iOS's own sound through a limiter~~, ~~louder~~, ~~both speakers on every boot~~, ~~Android's volume curve~~, ~~short sounds no longer cut off~~, ~~Sony's sound tuning~~, ~~turned down when the amplifiers get hot~~, then Android's speaker protection, and headphones, earpiece and microphones.
2. **Display**: ~~iOS in the panel's own shape~~, ~~the GPU does the scaling~~, ~~pictures in step with the panel~~, ~~half the pictures for a video of 30~~.
3. **Speed**: ~~CPU clock limited by temperature~~, ~~fewer flushes in the middle of a picture~~, ~~measure where a draw's time goes~~, ~~cheaper checks for changed surfaces~~, ~~draws kept to the part of the screen they cover~~, ~~no re-reading of pictures that have not changed~~, ~~cheaper labels~~, ~~only the touched parts of the screen read back~~, ~~less CPU time for each picture, first part~~, ~~CoreAnimation on Metal~~, ~~fewer full-screen passes~~, ~~the next picture begun while the GPU still draws the last~~, ~~video pictures read where they are~~, then the first tap after a start, fullscreen video for less GPU time, and video in a display layer of its own.
4. **Tweaks**: ~~a loader~~, ~~ElleKit~~, ~~Sileo with the Procursus packages~~, ~~tweaks in the home screen and in apps~~.
5. **Metal**: ~~Maps and Safari~~, ~~the whole screen~~, ~~Maps without flicker or hangs~~, then the Watch app's faces (built, not tested), and Metal for all apps.
6. **Power**: ~~rest with the screen off~~, ~~unneeded services off~~, then cores that power down.
7. **Video chip**: ~~start its firmware~~, ~~open a session~~, ~~decode H.264~~, ~~give it to iOS~~, ~~HEVC~~, ~~make H.264~~, ~~screen recording~~, then two videos at once.
8. **All eight cores**: an XNU with 4K pages, as an experiment.

## Credits

Based on [dipa-studio/ios-sweet](https://github.com/dipa-studio/ios-sweet), which put XNU on a Qualcomm phone with the iPhone X userland, on [MakrSas/ios-topaz](https://github.com/MakrSas/ios-topaz) for ARMv8.0 and the Gold hand-off, and on [NWylynko/ios-flame](https://github.com/NWylynko/ios-flame) for command-mode panels, WI-FI reference. The [HackiOS porting guide](https://hackiosx.dev/porting) shows the way through it all.

The Metal driver and the AIR compiler come from HakiOS (MIT; see the `ORIGIN` and `LICENSE` files in [`userland/gpu/metal`](userland/gpu/metal) and [`userland/mesa/air`](userland/mesa/air)). The audio plug-in is adapted from HackiOS and ios-topaz (MIT).

Also built on Apple's open-source releases, [Mesa](https://mesa3d.org), [blacktop/darwin-xnu-build](https://github.com/blacktop/darwin-xnu-build), and the Sony kernel sources kept by [whatawurst](https://github.com/whatawurst/android_kernel_sony_msm8998).

This repository's own code is under the [MIT licence](LICENSE); the patches to XNU and Mesa change code that keeps its own licence. iOS itself is Apple's and is not distributed here.
