# BloodMove — Arterial High-Speed File Engine (Pure Blood `v0.0.25`)

![BloodMove pulsing while actively transferring and switching channels](./media/bloodmove-pulsing-demo.gif)

A native Windows desktop **file moving & LAN transfer application** built in the **[Blood programming language](https://github.com/anomalyco/blood) (`v0.0.25`)** with a thin Win32 hardware/IO/Winsock2 shim (`native/win_platform.c`). It features a **Discord-inspired dark-crimson glass UI**, **procedural pulsing blood veins and wet clearcoat textures rendered in pure Blood**, and a **hardware-aware transfer engine** tuned automatically for NVMe SSD, SATA SSD, spinning HDD, USB, and LAN hardware.

> Built to push real file transfer speeds as close to your physical drive limits as Windows allows — without requiring Administrator privileges.

## Hands-On Screenshots

### `#quick-move` — Arterial Transfer Deck, Live Sparkline & Recent Transfers
![BloodMove quick-move screenshot](./media/quick-move.png)

### `#speed-bench` — Real Hardware Speed Comparison
![BloodMove speed-bench screenshot](./media/speed-bench.png)

### `#drive-health` — Non-Admin `DeviceIoControl` Hardware Probe
![BloodMove drive-health screenshot](./media/drive-health.png)

### `#lan-radar` — UDP Auto-Discovery & Tuned TCP Receive Vault
![BloodMove lan-radar screenshot](./media/lan-radar.png)

### `#vein-lab` — Pure-Blood Procedural Pulsing Veins & Dermal Texture Engine
![BloodMove vein-lab screenshot](./media/vein-lab.png)

## Real Measured Benchmark (`SAMSUNG MZVLB1T0HBLR-000L7`, NVMe PCIe SSD)

Measured inside the app (`.\bloodmove.exe --bench`, 64 MB payload on `C:`):

| Transfer Method | Throughput | Elapsed |
| --- | ---: | ---: |
| Naive `64 KB` Buffered Copy | `521.7–838.9 MB/s` | `76.3–122.7 ms` |
| **BloodMove HW-Tuned Overlapped Seq (`4 MB`, Pre-alloc, `QD2`)** | **`1.69–2.04 GB/s`** | **`30.6–37.1 ms`** |
| BloodMove Direct DMA (`FILE_FLAG_NO_BUFFERING`, `4 MB` aligned) | `740.8 MB/s – 1.24 GB/s` | `50.3–86.4 ms` |
| **Same-Volume Atomic Move (`O(1)` `MoveFileExW`)** | Instant metadata rename | **`0.96–3.37 ms`** |
| LAN TCP Loopback (`4 MB` buffers + FNV-1a verify, 16 MB) | `215.7–277.9 MB/s` | `57.6–74.2 ms` |

## Hardware-Aware Transfer Tuning

BloodMove probes volume metadata without admin rights using `CreateFileW(..., dwDesiredAccess = 0)` + `DeviceIoControl` (`StorageDeviceSeekPenaltyProperty`, `StorageDeviceProperty`, `StorageAccessAlignmentProperty`, `IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS`):

- **NVMe SSD**: `4 MB` aligned buffers, double-buffered overlapped `ReadFile`/`WriteFile` (`QD2`), pre-allocation (`FileEndOfFileInfo`), optional `FILE_FLAG_NO_BUFFERING` direct DMA (with automatic buffered fallback).
- **SATA SSD**: `2 MB` aligned buffers, `QD2`, pre-allocation.
- **Spinning HDD**: `8 MB` contiguous sequential sweep, **`QD1` / `1` worker** (avoids parallel head thrashing!), plus RAM-batch sequential mode when moving across partitions on the same physical disk.
- **USB / Removable**: `1 MB` sequential scan, `QD1`.
- **Same-Volume Move**: O(1) atomic `MoveFileExW` (files and entire folders).
- **Full UTF-8 & Safety**: Preserves non-ASCII paths (`æ`, `ø`, `å`, accents, spaces, long `\\?\` paths ≥ 248 chars), prevents same-path truncation and moving a folder into itself, supports multi-file drag-and-drop (`WM_DROPFILES`), clears read-only attributes on cross-volume move unlink, and optionally verifies **FNV-1a 64-bit checksums**.

## LAN Networking (`network.blood`)

- Binary `BLDM` wire protocol (28-byte LE header + FNV-1a verification ACK)
- Tuned Winsock2 TCP (`TCP_NODELAY`, `4 MB` `SO_SNDBUF`/`SO_RCVBUF`)
- Optional zero-copy `TransmitFile` fast path
- UDP broadcast peer auto-discovery (`47822`) + TCP receiver vault (`47821`)
- Built-in loopback network benchmark

## Controls & Shortcuts

| Action | Control |
| --- | --- |
| Move / Copy files or folders | Drag & drop onto window, or `Pick File` / `Pick Folder` / `Choose Dest` → `PULSE MOVE` |
| Switch channels | Click sidebar or press **`1`–`8`** |
| Switch mode (`MOVE` / `COPY` / `NET`) | Top-right pills or press **`M` / `C` / `N`** |
| Trigger transfer | Click `PULSE MOVE` or press **`Enter`** |

## Project Structure

- `package.blood` — Blood package manifest & Windows FFI linking
- `main.blood` — Native Windows GUI event loop, CLI benchmarks, self-tests & media exporter
- `types.blood` — Data models, hardware tuning policy & UTF-8 safe path helpers
- `ffi.blood` — `extern service WinPal` bindings & exact UTF-8 marshaling
- `transfer.blood` — Hardware probe, directory walker, O(1) rename, overlapped/direct DMA & benchmark runner
- `network.blood` — `BLDM` binary protocol, UDP LAN discovery & TCP receiver/sender
- `veins.blood` — Pure-Blood procedural Murray's-law vein field, cardiac dual-peak `lub-dub` wave, subsurface scattering, wet clearcoat speculars & bilinear upscaling
- `gfx.blood` — Pure-Blood alpha compositor, anti-aliased rounded glass shapes, icons, sparklines & font atlas renderer
- `ui.blood` — Discord-inspired layout, hit-testing & channel views
- `tests.blood` — Pure-Blood unit tests
- `native/win_platform.c` — Thin Win32 platform shim (windowing, `IFileOpenDialog`, `DeviceIoControl`, overlapped I/O, Winsock2, GDI font atlas)

## Build & Run (Windows)

Requires **Blood (`v0.0.25`)**, **LLVM/Clang**, and **Visual Studio 2022 Build Tools + Windows 10/11 SDK**.

```powershell
# Compile optimized native executable (~400 KB)
powershell -ExecutionPolicy Bypass -File .\build.ps1

# Launch native Windows GUI
.\bloodmove.exe

# Run built-in checks & benchmarks
.\bloodmove.exe --bench        # real storage benchmark inside .\test_arena\
.\bloodmove.exe --test-move    # end-to-end UTF-8, space, empty, tiny & folder move tests
.\bloodmove.exe --selftest-ui  # hitbox & action self-test
.\bloodmove.exe --media        # export screenshots + GIF frames to .\media\
```

## Run Unit Tests

```powershell
blood check
blood test
```
