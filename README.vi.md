# ios-poplar

[English](README.md) | **Tiếng Việt**

**iOS 16 của Apple chạy trên Sony Xperia XZ1.**

> **Tình trạng dự án: tạm dừng từ ngày 02/01/2027 vì bạn mình đã mượn máy và mình không còn máy để thử.** Hiện chưa có kế hoạch làm tiếp. Mã nguồn và hướng dẫn cài đặt vẫn để ở đây. Commit mới nhất có thay đổi hệ thống, `a09531b` (Stage 10C.88), đã build được nhưng chưa thử trên máy; commit gần nhất đã thử là `c59b461` (Stage 10C.87).

Đây là bản port của [dipa-studio/ios-sweet](https://github.com/dipa-studio/ios-sweet) (nhân XNU mã nguồn mở của Apple, xnu-8796, trên Redmi Note 10 Pro) sang Sony **Xperia XZ1** (`poplar`, Qualcomm **MSM8998** / Snapdragon 835), dựa trên [MakrSas/ios-topaz](https://github.com/MakrSas/ios-topaz) và [NWylynko/ios-flame](https://github.com/NWylynko/ios-flame). Phía trên nhân là **phần hệ thống iOS 16.7.16 (20H392) của iPhone X**: launchd, các tiến trình nền, backboardd và SpringBoard.

Tính đến **31/12/2026**, máy khởi động được vào **màn hình chính iOS** trên bốn nhân Gold, dùng được **cảm ứng, phím cứng, Wi-Fi, mạng qua USB, sạc pin và chỉnh độ sáng**. GPU Adreno 540 vẽ giao diện qua Mesa freedreno, bằng driver **Metal** của dự án hoặc bằng OpenGL ES; Bản đồ và Safari cũng dùng Metal. YouTube, Facebook và TikTok phát được video, có tiếng ở **cả hai loa**.

**Muốn thử?** Xem phần [Cài đặt dễ dàng](#cài-đặt-dễ-dàng-windows): chỉ cần một máy tính Windows, GitHub sẽ lo phần biên dịch.

> **Đây là bản thử nghiệm, chưa phải hệ điều hành để dùng hằng ngày.** Khi cài, **toàn bộ dữ liệu trong `userdata` bị xoá**, kể cả ứng dụng và tệp của Android. Phần lớn cơ chế bảo mật của Apple đang tắt, vì vậy đừng đăng nhập tài khoản cá nhân hay để dữ liệu riêng tư trên máy. Nhân được nạp vào RAM bằng `fastboot boot`; không có gì được ghi vào các phân vùng khởi động. Hãy sao lưu máy trước: các phân vùng `TA`, `persist` và modem của mỗi máy là duy nhất.

> **Cảm ơn HakiOS.** Driver Metal, trình biên dịch shader AIR, lớp OpenGL ES và plug-in âm thanh ở đây bắt nguồn từ HakiOS / [HackiOS](https://github.com/oosexgang/hackios-xnu-kernel). Xem phần [Ghi công](#ghi-công).

## Những gì đã chạy

| Phần | Tình trạng |
| --- | --- |
| Khởi động | Bootloader của Sony → `fastboot boot` shim của dự án → XNU → iOS |
| CPU | Bốn nhân Kryo 280 Gold (MPIDR `0x100`–`0x103`), trang nhớ 16K, từ 300 MHz đến 2,36 GHz, có giới hạn theo nhiệt độ. Các nhân Silver được cho nghỉ ([lý do](#vì-sao-chỉ-dùng-nhân-gold)) |
| Bộ nhớ trong | Driver UFS; phân vùng gốc iOS là HFS+ có journal nằm trong `userdata`, đọc và ghi được, tự mở rộng lên 48 GB |
| Màn hình | Tấm nền 1080×1920 kiểu command mode, qua MDP5. iOS thấy 1125×2001: bề ngang của iPhone X theo đúng tỉ lệ màn hình máy, rồi thu lại cho vừa. Hình được gửi khớp với nhịp 60 Hz của tấm nền, không bị xé hình |
| Giao diện | Màn hình khoá, màn hình chính, hình nền, Cài đặt, Safari, Bản đồ và các ứng dụng khác |
| GPU | Adreno 540 chạy trên Mesa freedreno. CoreAnimation vẽ toàn màn hình bằng driver Metal của dự án hoặc bằng OpenGL ES; với `metal_ca=1`, hai cách này luân phiên qua mỗi lần khởi động, và OpenGL sẽ thay thế nếu lần chạy Metal bị lỗi. Metal nhanh hơn. Bản đồ, Thời tiết và WebKit cũng có thiết bị Metal riêng. GPU bị treo sẽ được khởi động lại và chạy tiếp |
| Cảm ứng và phím | Cảm ứng Synaptics ClearPad, phím nguồn và phím âm lượng |
| Wi-Fi | WCN3990, 2,4 và 5 GHz, tự kết nối khi khởi động. Firmware lấy từ chính các phân vùng của máy |
| USB | Mạng nối với máy tính (`192.168.7.2`), kèm nhật ký nhân trực tiếp trên cổng UDP 5140 |
| Pin | Báo dung lượng, sạc và USB-PD ở 5 V và 9 V. Khi tắt màn hình, cảm ứng, âm thanh và Wi-Fi chuyển sang chế độ nghỉ |
| Độ sáng | Điều khiển đèn nền qua PMI8998 |
| Đồng hồ | Giữ giờ qua các lần khởi động lại nhờ đồng hồ thời gian thực của PMIC |
| Âm thanh | iOS phát ra cả hai loa: plug-in CoreAudio → DSP âm thanh → SLIMbus → codec WCD9335 → SoundWire → hai mạch khuếch đại WSA881x (`adsp=5`). Dùng đúng bộ chỉnh âm (EQ) của Sony cho từng loa và mức tăng 12 dB như Android, kèm bộ giới hạn để tránh méo tiếng và quá tải. Phím âm lượng theo đường cong âm lượng của Android, và máy tự giảm tiếng nếu mạch khuếch đại bị nóng. Loa sẵn sàng trước khi màn hình khoá hiện ra |
| Video | Chip video riêng của máy (Venus) giải mã **H.264 và HEVC** cho iOS, tối đa 1080p, nên CPU không phải làm việc này nữa. Ứng dụng dùng chip qua VideoToolbox, nhờ một plug-in của dự án (`-vid`). Khi phát video 30 hình mỗi giây, màn hình cũng chỉ vẽ 30 lần mỗi giây để đỡ tốn pin. Phần **nén** H.264 bằng chip, dùng khi quay màn hình và xuất video, cũng đã hoạt động: **quay được màn hình** và video quay được lưu vào Ảnh |
| Dịch vụ nền | 14 dịch vụ không cần thiết trên máy này được tắt ngay từ lúc khởi động (`svc_off=0` để bật lại) |
| Tweak | Chạy qua [ElleKit](https://github.com/tealbathingsuit/ellekit), trong màn hình chính và các ứng dụng. Sileo cùng các gói Procursus cũng chạy và tải được nguồn, nhưng phần cài đặt dễ dàng bên dưới không kèm theo Sileo: gói này được tạo riêng bằng `tools/mk-jb.py` |

## Những gì chưa chạy

- **Âm thanh chỉ phát ra loa ngoài**: chưa có tai nghe, loa thoại và micro. Âm thanh đã được tinh chỉnh theo thông số của Sony, nhưng chưa dùng phần bảo vệ loa của Android, vốn đo loa ngay trong lúc phát. Thay vào đó, loa được bảo vệ bằng mức giới hạn công suất thận trọng hơn, nên khi mở nhạc to ở âm lượng tối đa, tiếng có thể nhỏ đi một chút sau một lúc. Có lần khởi động chip âm thanh chạy lỗi; driver tự nhận ra và khởi động lại chip, tối đa năm lần.
- **Chưa có Bluetooth, mạng di động, camera, cảm biến, GPS và Secure Enclave.** `bluetoothd` và `fairplayd` liên tục tự khởi động lại.
- **Tốc độ**: với Metal, màn hình chính và thao tác cuộn phần lớn đã mượt, khoảng 48 hình mỗi giây ở những lúc nặng, nhưng lần chạm đầu tiên sau khi khởi động vẫn giật và thư mục mở còn chậm. Khi phát video, `backboardd` (tiến trình vẽ màn hình) chiếm khoảng 40% một nhân ở chế độ toàn màn hình, 52% ở trình phát nhỏ và 60% với video 1080p 60 hình mỗi giây. Lúc vào và ra chế độ toàn màn hình còn hơi trễ.
- **Nhiệt và pin**: máy ấm lên khi dùng. Khi tắt màn hình, máy vẫn tốn khoảng 2 W vì các nhân chưa tắt nguồn hẳn được: khoảng 5% pin trong 15 phút.
- **Vài lỗi hiển thị nhỏ**: nhiều mặt đồng hồ trong thư viện của ứng dụng Watch hiện thành màu hồng tím đặc (Stage 10C.88 có thể sửa được lỗi này, nhưng chưa thử trên máy), và khung thư mục đôi khi trắng lên trong chốc lát.
- **Chip video** chỉ làm một việc mỗi lúc. Video thứ hai, hoặc video đang phát trong lúc quay màn hình, sẽ do CPU giải mã. VP9 thì luôn do CPU giải mã.
- **Chỉ dùng 4 trên 8 nhân.**
- **Bảo mật đang tắt**: không kiểm tra chặt chữ ký mã và sandbox, không mã hoá dữ liệu.

## Poplar khác topaz và flame thế nào

| | ios-topaz | ios-flame | **ios-poplar** |
| --- | --- | --- | --- |
| Máy | Redmi Note 12 4G | Pixel 4 | **Xperia XZ1** |
| SoC | SM6225, Snapdragon 685 | SM8150, Snapdragon 855 | **MSM8998, Snapdragon 835** |
| CPU | 4× A53 + 4× loại A73, ARMv8.0 | 4× A55 + 4× loại A76, ARMv8.2 | **4× A53 + 4× loại A73, ARMv8.0** |
| Trang nhớ 16K | Chỉ nhân Gold | Tất cả các nhân | **Chỉ nhân Gold** |
| Tấm nền | 1080×2400, video mode | 1080×2280, command mode | **1080×1920, command mode** |
| Framebuffer lúc khởi động | `0x5c000000` | `0x9c400000` | **`0x9d400000`** |
| UFS | `0x04804000` | `0x01d84000` | **`0x01da4000`** |
| Cảm ứng | FocalTech FT5452 | STMicro FTS | **Synaptics ClearPad, RMI4 qua I²C** |
| USB | `0x04e00000` | `0x0a600000` | **`0x0a800000`** |

### Vì sao chỉ dùng nhân Gold

iOS dùng trang nhớ 16K trên mọi nhân CPU, còn nhân Silver không dịch được loại trang này. Bootloader khởi động trên một nhân Silver, nên shim đánh thức một nhân Gold, cho nhân đầu nghỉ rồi chạy XNU từ nhân Gold đó. Muốn dùng cả tám nhân thì cần XNU với trang 4K; việc này để thử nghiệm sau.

Các nhân này cũng là ARMv8.0, trong khi phần hệ thống của iPhone X dùng các lệnh atomic mới hơn. Nhân XNU được biên dịch cho Cortex-A53 và mô phỏng những lệnh đó khi ứng dụng dùng đến.

## Quá trình khởi động

```
Bootloader Sony (đã mở khoá)
  -> fastboot boot                     (chỉ trong RAM)
     -> shim trên nhân Silver: màn hình, nhật ký, đánh thức nhân Gold 0x100, rồi nghỉ
        -> shim trên nhân Gold: thiết lập GIC, giải nén payload
           -> XNU + Apple Device Tree + boot-args + các tệp /poplar
              -> driver UFS -> phân vùng gốc HFS+ trong userdata
                 -> launchd -> backboardd + SpringBoard
                    -> Mesa và Metal từ /poplar
```

## Trong kho mã có gì

| Đường dẫn | Nội dung |
| --- | --- |
| `shim/` | Phần khởi động chạy trực tiếp trên phần cứng: màn hình, nhật ký, chuyển sang nhân Gold, thiết lập GIC, nạp payload |
| `xnu/patches/` | Các bản vá XNU, CI áp dụng theo thứ tự: `0001`–`0079` của sweet, `0080`–`0083` của topaz, `0084`–`0094` của poplar, mỗi bản cho một phần |
| `userland/gpu/` | Lớp OpenGL ES cho CoreAnimation, driver Metal, các bản sửa được nạp vào tiến trình, các bài thử GPU |
| `userland/mesa/` | Bản vá Mesa, phần thay thế libdrm và trình biên dịch AIR (shader của Metal) |
| `userland/audio/` | Plug-in CoreAudio phát tiếng qua `/dev/poplar-audio` |
| `tools/mkadt.py` | Tạo Apple Device Tree cho poplar, với nhận dạng iPhone X |
| `tools/mkpayload.py`, `tools/pack_bootimg.py` | Đóng gói nhân, device tree và các tệp thành ảnh khởi động |
| `tools/mkiosroot.sh`, `tools/sweet-root-tweaks.py` | Tạo và chỉnh ảnh phân vùng gốc iOS |
| `tools/step0-collect.ps1` | Sao lưu các phân vùng riêng của máy và thu thập mô tả phần cứng |
| `tools/poplar-usbnet.ps1`, `tools/poplar-log-pull.ps1` | Đọc nhật ký nhân trực tiếp qua USB, hoặc từ bộ nhớ khi ở TWRP |
| `.github/workflows/` | Các bản build trên CI: nhân, Mesa và Metal, phân vùng gốc iOS |
| [`NOTES.md`](NOTES.md) | Ghi chú phần cứng (tiếng Anh): bản đồ bộ nhớ, màn hình, cảm ứng, Wi-Fi, sạc, xung CPU |

## Cài đặt dễ dàng (Windows)

Bạn không cần Mac hay Linux: GitHub sẽ biên dịch nhân, thư viện đồ hoạ và ảnh iOS trong bản sao kho mã của riêng bạn, còn máy tính chỉ đóng gói chúng lại.

> **Đọc phần này trước**
> - **Mọi thứ trên điện thoại sẽ bị xoá**: ứng dụng, ảnh và tệp.
> - Đây là bản thử nghiệm. Bạn tự chịu rủi ro.
> - Dự án được làm và thử trên **Xperia XZ1 (`poplar`)**, bản KDDI SOV36. **XZ1 Compact (`lilac`)** và **XZ Premium (`maple`)** **chưa được thử**: chúng dùng cùng con chip nhưng màn hình khác, nên nhiều khả năng bạn sẽ phải sửa mã. Bộ nhớ của những máy đó cũng sẽ bị xoá.

**Cần chuẩn bị**

- Điện thoại **đã mở khoá bootloader**, cáp USB và máy tính Windows 10 hoặc 11 còn trống khoảng **30 GB**
- Một tài khoản [GitHub](https://github.com) miễn phí
- Một bản recovery cho `poplar`, ví dụ TWRP hoặc OrangeFox, dạng tệp `.img`

### 1. Cài công cụ

Mở **PowerShell** và chạy:

```powershell
winget install Python.Python.3.13 Google.PlatformTools
```

Đóng PowerShell rồi mở lại, sau đó chạy:

```powershell
python -m pip install lz4 zstandard ziglang
```

### 2. Sao chép kho mã và bắt đầu build

Tất cả đều làm trong trình duyệt, sau khi đăng nhập GitHub:

1. Mở [kho mã này](https://github.com/VictorX6996/ios-poplar), bấm **Fork** rồi **Create fork**. Bạn đã có bản sao của riêng mình.
2. Trong bản sao đó, mở thẻ **Actions** và bấm nút màu xanh lá để cho phép chạy workflow.
3. Chạy ba bản build. Với mỗi bản, chọn tên ở danh sách bên trái, bấm **Run workflow**, rồi bấm nút **Run workflow** màu xanh lá:

| Workflow | Thiết lập |
| --- | --- |
| **xnu** | Giữ nguyên tất cả |
| **mesa** | Chọn `macos-15` ở mục *Runner label* |
| **iOS 16 Root Image (poplar)** | Không có |

Đợi đến khi cả ba đều có dấu tích xanh. Ở đây, nhân và ảnh iOS mỗi thứ mất 10 đến 15 phút; thời gian chờ máy trống có thể lâu hơn.

Trong lúc đợi, hãy tải mã về: ở trang đầu của bản sao, bấm **Code → Download ZIP**. Sau đó:

1. Bấm chuột phải vào tệp `ios-poplar-main.zip` vừa tải, chọn **Extract All…** (Giải nén tất cả), rồi bấm **Extract**.
2. Mở thư mục vừa giải nén cho đến khi thấy tệp `README.md` và thư mục `tools`.
3. Bấm vào thanh địa chỉ của cửa sổ đó, gõ `powershell` rồi nhấn Enter. Chạy mọi lệnh bên dưới trong cửa sổ PowerShell vừa mở.

### 3. Sao lưu điện thoại

Tắt máy, giữ phím **Tăng âm lượng** và cắm cáp USB: đèn chuyển sang màu xanh dương nghĩa là máy đang ở chế độ **fastboot**. Chạy recovery mà không cần cài vào máy:

```powershell
fastboot devices
fastboot boot C:\path\to\recovery.img
```

Khi recovery đã lên:

```powershell
powershell -ExecutionPolicy Bypass -File .\tools\step0-collect.ps1
```

Lệnh này tạo các thư mục `backup\`, `dtb\` và `stock\`. **Hãy chép `backup\` sang một nơi khác nữa, và đừng chia sẻ cho ai**: trong đó có khoá và dữ liệu hiệu chỉnh sóng chỉ có ở máy của bạn.

### 4. Tải các tệp GitHub đã build

Trong trang **Actions**, mở từng bản build đã xong, kéo xuống mục **Artifacts** và bấm vào tên để tải:

| Bản build | Tệp | Giải nén vào |
| --- | --- | --- |
| **xnu** | `xnu-kernel.zip` | `build` |
| **mesa** | `poplar-mesa-ios.zip` | `build` |
| **iOS 16 Root Image (poplar)** | `ios16-root-simg.zip`, hơn 5 GB | `ios16-root-simg` |

Rồi giải nén:

1. Trong thư mục `ios-poplar-main`, cạnh tệp `README.md`, tạo hai thư mục mới: `build` và `ios16-root-simg`.
2. Bấm chuột phải vào từng tệp ZIP, chọn **Extract All…** (Giải nén tất cả), bấm **Browse…**, chọn đúng thư mục trong bảng rồi bấm **Extract**.
3. Kiểm tra: `build` phải có `kernel.development.sweet` và `poplar-stage9c.tar`, còn `ios16-root-simg` phải có các tệp kết thúc bằng `part-00`, `part-01`, v.v. Các tệp phải nằm ngay trong hai thư mục này, không nằm trong một thư mục con.

Sau đó ghép ảnh iOS lại, trong cửa sổ PowerShell đã mở ở bước 2:

```powershell
python tools/unzstd_parts.py
```

Lệnh này tạo ra `ios16-root.simg`, khoảng 12 GB. Sau đó bạn có thể xoá ba tệp ZIP.

Ảnh iOS này thuộc về Apple, mà tệp build trong bản sao công khai thì người khác cũng tải được. Vì vậy, khi đã tải xong hãy xoá bản build đó: trong trang **Actions**, bấm **…** bên cạnh nó rồi chọn **Delete workflow run**.

### 5. Tạo ảnh khởi động

Trước hết là mô tả phần cứng của iPhone X, một tệp nhỏ từ máy chủ của Apple:

```powershell
$ipsw = 'https://updates.cdn-apple.com/2025FallFCS/fullrestores/122-77006/1158E502-D76D-4226-AA06-ED5E30CD1111/iPhone10,3,iPhone10,6_16.7.16_20H392_Restore.ipsw'
python tools/remotezip.py $ipsw DeviceTree.d22ap.im4p research/ipsw-x
python tools/im4p.py research/ipsw-x/Firmware/all_flash/DeviceTree.d22ap.im4p research/ipsw-x/d22ap.adt
```

Sau đó đóng gói tất cả:

```powershell
$bootArgs = 'debug=0xc serial=3 cpus=4 -noprogress rd=ufsroot0 unentitled_ios_sim_launch=1 ignition_level=1 wdt_test=no_user_checkin ufsrw=1 launchd_unsecure_cache=1 wdt=-1 ufslogsecs=1 sweetfb_noconsole=1 metal=1 metal_webgl=1 metal_align=1 adsp=5 -vid metal_ca=1 poplar_inject=/poplar/lib/libpoplar-inject.dylib,backboardd,containermanagerd,PosterBoard,mediaserverd,MediaRemoteUI,com.apple.WebKit.GPU,com.apple.WebKit.WebContent'
$env:EMBED_PAYLOAD = '0'
python tools/mkadt.py build/poplar.adt
python tools/mkpayload.py build/kernel.development.sweet build/poplar.adt build/payload.bin --stage build/poplar-stage9c.tar --cmdline $bootArgs
python tools/compress-stage-payload.py build/payload.bin build/payload-lz4.bin
python shim/build.py build/payload-lz4.bin build/poplar-boot.img
```

Kết quả là `build\poplar-boot.img`, khoảng 30 MB.

### 6. Cài iOS và khởi động

Đưa máy về fastboot lần nữa (tắt máy, giữ **Tăng âm lượng**, cắm USB). **Lệnh đầu tiên xoá bộ nhớ của điện thoại**; chỉ cần chạy một lần:

```powershell
fastboot flash userdata ios16-root.simg
fastboot boot build/poplar-boot.img
```

**Những lần sau muốn vào iOS**, chỉ cần chạy lệnh cuối. Ảnh khởi động chỉ nằm trong RAM, nên khi khởi động lại, máy sẽ quay về hệ thống cũ. Lúc đầu hãy để **âm lượng nhỏ**.

**Muốn quay lại Android**, chọn *Format data* trong recovery rồi khởi động lại. Android sẽ như mới; các tệp cũ đã mất.

### Khi gặp trục trặc

| Vấn đề | Cách xử lý |
| --- | --- |
| `fastboot devices` không hiện gì | Đổi cáp hoặc cổng USB, rồi cài driver *Android Bootloader Interface* trong mục cập nhật tuỳ chọn của Windows Update |
| Bản build cứ ở trạng thái *queued* | Máy miễn phí đang bận, hãy đợi. Với Mesa, kiểm tra xem bạn đã chọn runner `macos-15` chưa |
| `No module named ...` | Chạy lại dòng `pip install` ở bước 1 |
| Không tìm thấy `stock/header.txt` hoặc `stock/dtb` | Bước 3 chưa xong; hãy chạy lại |
| Máy tự khởi động lại, hoặc ứng dụng bị treo | Chuyện này có thể xảy ra. Khởi động lại iOS, và đọc nhật ký theo cách ở [phần dưới](#tham-số-khởi-động-và-nhật-ký) |

## Tự tạo phân vùng gốc iOS

Có thể làm thay cho bản build `iosroot.yml`, trên Linux có `apfs-fuse`, `hfsprogs` và `img2simg`, với ba tệp `.dmg` lấy từ IPSW:

```sh
bash tools/mkiosroot.sh OS.dmg SystemOS.dmg AppOS.dmg ios16-root.img 16G
sudo mkdir -p /mnt/iosroot
sudo mount -t hfsplus -o loop,force ios16-root.img /mnt/iosroot
sudo python3 tools/sweet-root-tweaks.py /mnt/iosroot
sudo umount /mnt/iosroot
img2simg ios16-root.img ios16-root.simg
```

Các tệp của Apple, Sony và Qualcomm, cùng những tệp riêng của từng máy (`backup/`, `stock/`, `dtb/`, `research/`), không có trong kho mã này và không được đưa vào.

## Tham số khởi động và nhật ký

| Tham số | Tác dụng |
| --- | --- |
| `cpus=4` | Dùng cả bốn nhân Gold |
| `rd=ufsroot0 ufsrw=1` | Phân vùng gốc trong `userdata`, cho phép ghi |
| `metal=1`, `metal_webgl=1`, `metal_align=1` | Thiết bị Metal, cho WebKit dùng Metal, và cách căn bề mặt mà GPU cần |
| `metal_ca=1` | Metal và OpenGL luân phiên vẽ toàn màn hình qua mỗi lần khởi động. Không có tham số này thì luôn dùng OpenGL |
| `-vid` | Khởi động chip video. Không có tham số này thì CPU giải mã video |
| `svc_off=0` | Bật lại 14 dịch vụ nền đã bị tắt |
| `poplar_inject=LIB,NAMES` | Các tiến trình nạp bản sửa của dự án |
| `sweetfb_noconsole=1` | Ngừng in chữ của nhân khi iOS hiện hình đầu tiên |
| `adsp=5` | Đưa âm thanh của iOS ra loa. Mặc định tắt; `1` đến `4` là các bước thử trước đó, trong đó `4` phát âm thử |

Cả dòng phải ngắn hơn 600 byte: shim không còn chỗ cho phần dài hơn.

Để xem nhật ký nhân trực tiếp qua USB trên Windows (lần đầu hãy mở PowerShell bằng quyền quản trị viên):

```powershell
powershell -ExecutionPolicy Bypass -File .\tools\poplar-usbnet.ps1 -Out logs\xnu-usb.txt
```

## Kế hoạch

Dự án đang tạm dừng. Dưới đây là những việc đã xong và những việc sẽ làm tiếp nếu dự án được nối lại.

1. **Loa**: ~~khởi động DSP âm thanh~~, ~~truyền tín hiệu im lặng~~, ~~kết nối tới codec~~, ~~phát âm thử nhỏ~~, ~~âm thanh của iOS qua bộ giới hạn~~, ~~to hơn~~, ~~cả hai loa chạy ở mọi lần khởi động~~, ~~đường cong âm lượng của Android~~, ~~âm ngắn không còn bị mất~~, ~~tinh chỉnh âm thanh của Sony~~, ~~giảm tiếng khi mạch khuếch đại nóng~~, tiếp theo là phần bảo vệ loa của Android, rồi tai nghe, loa thoại và micro.
2. **Màn hình**: ~~iOS theo đúng tỉ lệ tấm nền~~, ~~GPU lo việc thu phóng~~, ~~hình khớp nhịp với tấm nền~~, ~~giảm một nửa số hình khi phát video 30 hình mỗi giây~~.
3. **Tốc độ**: ~~xung CPU giới hạn theo nhiệt độ~~, ~~bớt số lần xả lệnh giữa một hình~~, ~~đo xem thời gian vẽ mất vào đâu~~, ~~kiểm tra bề mặt thay đổi nhanh hơn~~, ~~chỉ vẽ trong phần màn hình cần vẽ~~, ~~không đọc lại những hình chưa thay đổi~~, ~~vẽ nhãn chữ nhẹ hơn~~, ~~chỉ đọc lại phần màn hình cần dùng~~, ~~giảm thời gian CPU cho mỗi hình, phần đầu~~, ~~chạy CoreAnimation trên Metal~~, ~~bớt số lượt vẽ cả màn hình~~, ~~bắt đầu hình kế tiếp khi GPU còn đang vẽ hình trước~~, ~~đọc thẳng hình của video, không chép lại~~, tiếp theo là lần chạm đầu tiên sau khi khởi động, giảm thời gian GPU cho video toàn màn hình, và đưa video vào một lớp hiển thị riêng.
4. **Tweak**: ~~bộ nạp~~, ~~ElleKit~~, ~~Sileo cùng các gói Procursus~~, ~~tweak trong màn hình chính và các ứng dụng~~.
5. **Metal**: ~~Bản đồ và Safari~~, ~~toàn màn hình~~, ~~Bản đồ không còn nhấp nháy hay bị treo~~, tiếp theo là các mặt đồng hồ trong ứng dụng Watch (đã build, chưa thử), và Metal cho mọi ứng dụng.
6. **Điện năng**: ~~nghỉ khi tắt màn hình~~, ~~tắt các dịch vụ không cần thiết~~, tiếp theo là cho các nhân tắt nguồn.
7. **Chip video**: ~~khởi động firmware~~, ~~mở phiên làm việc~~, ~~giải mã H.264~~, ~~đưa vào iOS~~, ~~HEVC~~, ~~nén H.264~~, ~~quay màn hình~~, tiếp theo là hai video cùng lúc.
8. **Cả tám nhân**: XNU với trang nhớ 4K, dạng thử nghiệm.

## Ghi công

Dự án dựa trên [dipa-studio/ios-sweet](https://github.com/dipa-studio/ios-sweet), nơi đưa XNU lên điện thoại Qualcomm với phần hệ thống của iPhone X; [MakrSas/ios-topaz](https://github.com/MakrSas/ios-topaz) cho ARMv8.0 và cách chuyển sang nhân Gold; và [NWylynko/ios-flame](https://github.com/NWylynko/ios-flame) cho tấm nền command mode và tham khảo về Wi-Fi. [Hướng dẫn port của HackiOS](https://hackiosx.dev/porting) chỉ ra toàn bộ con đường.

Driver Metal và trình biên dịch AIR đến từ HakiOS (giấy phép MIT; xem các tệp `ORIGIN` và `LICENSE` trong [`userland/gpu/metal`](userland/gpu/metal) và [`userland/mesa/air`](userland/mesa/air)). Plug-in âm thanh được chỉnh sửa từ HackiOS và ios-topaz (MIT).

Dự án cũng dùng mã nguồn mở của Apple, [Mesa](https://mesa3d.org), [blacktop/darwin-xnu-build](https://github.com/blacktop/darwin-xnu-build), và mã nguồn nhân của Sony do [whatawurst](https://github.com/whatawurst/android_kernel_sony_msm8998) lưu giữ.

Mã riêng của kho này theo [giấy phép MIT](LICENSE); các bản vá cho XNU và Mesa sửa mã vẫn giữ giấy phép gốc. Bản thân iOS thuộc về Apple và không được phân phối ở đây.
