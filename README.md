# sbpipe — character device hoạt động như pipe

Bài tập lớn cuối học phần **Lập trình điều khiển thiết bị** (ELT3297, UET–VNU, HK I 2026–2027).

`sbpipe` được phát triển từ driver `simplebuf` (Lab 5.3): module tạo hai thiết bị
`/dev/sbpipe0` và `/dev/sbpipe1`, mỗi thiết bị có ring buffer, mutex và wait queue riêng.
Nhiều tiến trình có thể đọc/ghi đồng thời mà không byte nào bị mất, bị đọc hai lần hay bị trộn lẫn.

| Thành phần | Mô tả |
|---|---|
| `driver/sbpipe.c` | mã nguồn driver |
| `driver/Makefile` | build `sbpipe.ko` và ba bản lỗi cố ý (`make faults`) |
| `tests/sbpipe_test.c` | các test case viết bằng C + pthreads |
| `tests/run_tests.sh` | script duy nhất chạy toàn bộ bộ test, mã thoát 0 khi tất cả đạt |
| `qemu/` | script build kernel Linux 7.0 arm64 (bật lockdep, KASAN…), tạo initramfs và chạy QEMU |
| `logs/` | log và dmesg của lần chạy cuối (`main`) và của 3 bản driver lỗi (`fault1..3`) |

## Nền tảng

- QEMU `virt` ARM64 (`-cpu cortex-a57 -smp 4 -m 2048`), chạy trong WSL2 Ubuntu 26.04.
- Kernel Linux **7.0.14** build từ mã nguồn kernel.org với `defconfig` + `qemu/debug.config`
  (`PROVE_LOCKING`, `DEBUG_ATOMIC_SLEEP`, `DEBUG_MUTEXES`, `DEBUG_SPINLOCK`, `KASAN`,
  `DETECT_HUNG_TASK`, …).
- Toolchain: `aarch64-linux-gnu-gcc`.

## Chuẩn bị môi trường (một lần)

```sh
sudo apt-get install qemu-system-arm gcc-aarch64-linux-gnu flex bison bc \
                     libssl-dev libelf-dev cpio
./qemu/build_kernel.sh      # tải và build Linux 7.0.14 vào ~/sbpipe-env
./qemu/make_rootfs.sh       # initramfs busybox arm64
```

## Biên dịch

```sh
make -C driver              # driver/sbpipe.ko
make -C driver faults       # driver/build/fault{1,2,3}/sbpipe.ko
make -C tests               # tests/sbpipe_test (liên kết tĩnh, arm64)
```

`KDIR`, `ARCH`, `CROSS_COMPILE` có thể ghi đè, ví dụ build cho máy đang chạy:
`make -C driver KDIR=/lib/modules/$(uname -r)/build ARCH= CROSS_COMPILE=`.

## Chạy

Thư mục repo được chia sẻ vào guest tại `/mnt/host` qua 9p, nên không cần chép file.

```sh
./qemu/run_qemu.sh main         # chạy toàn bộ bộ test với sbpipe.ko rồi tắt máy
./qemu/run_qemu.sh fault1       # chạy bộ test với bản cố ý bỏ lock
./qemu/run_qemu.sh              # vào shell trong guest để thao tác tay
```

Trong guest (thao tác tay):

```sh
insmod /mnt/host/driver/sbpipe.ko capacity=4096
echo hello > /dev/sbpipe0 &
cat /dev/sbpipe0
cd /mnt/host/tests && ./run_tests.sh       # hoặc STRESS_SECS=120 ./run_tests.sh
```

Log được ghi vào `logs/run_<nhãn>.log`, dmesg vào `logs/dmesg_<nhãn>.txt`.

## Bản lỗi cố ý (`SBPIPE_FAULT`)

| Giá trị | Lỗi | Test phát hiện |
|---|---|---|
| 1 | bỏ hoàn toàn lock | TC14 (stress), TC08 |
| 2 | tiến trình ghi ngủ trong khi vẫn giữ mutex | TC07, TC15 (treo → watchdog) |
| 3 | dùng spinlock, `copy_*_user()` chạy khi giữ spinlock | TC16 (dmesg: *sleeping function called from invalid context*) |

## Danh sách test case

| Mã | Yêu cầu |
|---|---|
| TC01 | nạp module, `/dev/sbpipe0`, `/dev/sbpipe1` tự tạo, major động |
| TC02 | `lseek()` → `ESPIPE` |
| TC03 | `read()` có dữ liệu: tối đa số byte yêu cầu, FIFO, xóa khỏi buffer |
| TC04 | `read()` rỗng, còn writer: ngủ đến khi có dữ liệu |
| TC05 | `read()` rỗng, hết writer: trả về 0 |
| TC06 | `write()` còn chỗ: ghi nhiều nhất có thể |
| TC07 | `write()` buffer đầy: ngủ đến khi có chỗ |
| TC08 | `write()` ≤ 64 byte không xen kẽ |
| TC09 | `O_NONBLOCK` → `EAGAIN` |
| TC10 | tín hiệu khi đang ngủ → `-ERESTARTSYS` |
| TC11 | con trỏ user lỗi → `EFAULT`, buffer không đổi |
| TC12 | `poll()` |
| TC13 | `rmmod` khi còn file mở; gỡ sạch |
| TC14 | stress 4 writer + 4 reader ≥ 60 s, dữ liệu tự kiểm chứng |
| TC15 | không ngủ khi giữ lock mà bên đánh thức cần |
| TC16 | dmesg không có oops/BUG/WARNING |
| TC17 | hai thiết bị không dùng chung trạng thái |
| TC18 | luồng byte lớn, kích thước ngẫu nhiên, vòng qua biên buffer |
| TC19 | tham số `capacity`; giá trị sai bị từ chối, không rò tài nguyên |

## Tác giả

Phạm Trung Sỹ — 23020869
