#ifndef BM_PLATFORM_H
#define BM_PLATFORM_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// Shared ABI structs (must match ffi.blood @repr(C) layout exactly)

typedef struct BmEvent {
    int32_t kind;     // 0=none,1=move,2=down,3=up,4=wheel,5=key,6=char,7=resize,8=close,9=drop
    int32_t x;
    int32_t y;
    int32_t a;        // button / delta / vk / codepoint / w
    int32_t b;        // modifiers / h / drop_index
    int32_t c;
} BmEvent;

typedef struct BmHwInfo {
    uint32_t drive_kind;       // 0=Unknown,1=NVMe,2=SATA_SSD,3=HDD,4=USB,5=Network,6=RAM
    uint32_t bus_type;         // Windows STORAGE_BUS_TYPE codes (17=NVMe,11=SATA,7=USB,10=SAS,1=SCSI)
    uint32_t seek_penalty;     // 1=HDD spinning, 0=SSD/Flash, 2=Unknown
    uint32_t logical_sector;   // e.g. 512
    uint32_t physical_sector;  // e.g. 512 or 4096
    uint32_t disk_number;      // physical disk index (0xFFFFFFFF if unknown)
    uint32_t removable;        // 1 if removable
    uint32_t flags;            // bit0=ok, bit1=ssd_detected, bit2=geom_ok
    uint64_t total_bytes;
    uint64_t free_bytes;
} BmHwInfo;

typedef struct BmDirEntry {
    uint64_t size;
    uint64_t mtime_100ns;
    uint32_t is_dir;
    uint32_t attrs;
} BmDirEntry;

// Platform ID: 0=Windows, 1=Linux, 2=macOS
uint32_t bm_platform_id(void);

// Timing / System
uint64_t bm_now_ns(void);
void bm_sleep_ms(uint32_t ms);
uint32_t bm_cpu_count(void);
uint64_t bm_total_ram_bytes(void);
size_t bm_get_hostname(uint8_t *out, size_t cap);
size_t bm_get_cwd(uint8_t *out, size_t cap);

// Window & Events
int32_t bm_win_open(const uint8_t *title_utf8, size_t title_len, int32_t w, int32_t h);
void bm_win_close(void);
int32_t bm_win_poll(BmEvent *out, int32_t max_count);
void bm_win_present(const uint32_t *pixels_bgra, int32_t w, int32_t h);
int32_t bm_win_width(void);
int32_t bm_win_height(void);
int32_t bm_win_should_close(void);
void bm_win_set_cursor_hand(int32_t is_hand);
void bm_win_flush_events(void);
size_t bm_win_get_drop(int32_t index, uint8_t *out, size_t cap);

// Native Dialogs & Clipboard
size_t bm_pick_file(uint8_t *out, size_t cap);
size_t bm_pick_folder(uint8_t *out, size_t cap);
size_t bm_get_clipboard(uint8_t *out, size_t cap);

// Font Atlas
int32_t bm_build_font_atlas(
    const uint8_t *face_utf8,
    size_t face_len,
    int32_t px_size,
    int32_t bold,
    uint8_t *out_alpha,
    int32_t atlas_w,
    int32_t atlas_h,
    int32_t *out_metrics,
    int32_t *out_line_h
);

// Hardware Probe
int32_t bm_hw_probe(
    const uint8_t *path_utf8,
    size_t path_len,
    BmHwInfo *out,
    uint8_t *out_model,
    size_t model_cap,
    size_t *out_model_len
);

// High-Speed File I/O
uint64_t bm_fs_open(const uint8_t *path_utf8, size_t path_len, uint32_t flags, uint64_t prealloc_bytes);
uint64_t bm_fs_open_rw_existing(const uint8_t *path_utf8, size_t path_len);
int32_t bm_fs_set_eof(uint64_t handle, uint64_t size_bytes);
void bm_fs_close(uint64_t handle);
int64_t bm_fs_read_raw(uint64_t handle, uint8_t *buf, uint32_t len);
int64_t bm_fs_write_raw(uint64_t handle, const uint8_t *buf, uint32_t len);
int32_t bm_fs_flush(uint64_t handle);
int32_t bm_fs_seek(uint64_t handle, uint64_t offset);
int32_t bm_fs_copy_pipeline(
    const uint8_t *src_utf8, size_t src_len,
    const uint8_t *dst_utf8, size_t dst_len,
    uint32_t chunk_bytes,
    uint32_t sector_align,
    uint32_t queue_depth,
    uint32_t mode_flags,
    uint64_t *out_bytes,
    uint64_t *out_hash,
    uint64_t *progress_atomic
);
int32_t bm_fs_move_fast(const uint8_t *src_utf8, size_t src_len, const uint8_t *dst_utf8, size_t dst_len);
int32_t bm_fs_delete(const uint8_t *path_utf8, size_t path_len);
int32_t bm_fs_rmdir(const uint8_t *path_utf8, size_t path_len);
uint32_t bm_fs_last_error(void);
int32_t bm_fs_mkdir_all(const uint8_t *path_utf8, size_t path_len);
int32_t bm_fs_stat(const uint8_t *path_utf8, size_t path_len, BmDirEntry *out);
int32_t bm_fs_same_volume(const uint8_t *a_utf8, size_t a_len, const uint8_t *b_utf8, size_t b_len);
uint32_t bm_fs_get_drive_mask(void);
uint64_t bm_fs_find_first(
    const uint8_t *pattern_utf8, size_t pattern_len,
    uint8_t *out_name, size_t name_cap, size_t *out_name_len,
    BmDirEntry *out_entry
);
int32_t bm_fs_find_next(
    uint64_t find_handle,
    uint8_t *out_name, size_t name_cap, size_t *out_name_len,
    BmDirEntry *out_entry
);
void bm_fs_find_close(uint64_t find_handle);

// Network Layer
int32_t bm_net_init(void);
uint64_t bm_net_tcp_listen(uint16_t port, int32_t buf_bytes);
uint64_t bm_net_tcp_accept(uint64_t listen_h, uint32_t *out_ip_be, int32_t buf_bytes);
uint64_t bm_net_tcp_connect(const uint8_t *host_utf8, size_t host_len, uint16_t port, int32_t buf_bytes);
int32_t bm_net_send_all(uint64_t sock_h, const uint8_t *buf, uint32_t len);
int32_t bm_net_recv_all(uint64_t sock_h, uint8_t *buf, uint32_t len);
int32_t bm_net_recv_some(uint64_t sock_h, uint8_t *buf, uint32_t cap);
int32_t bm_net_transmit_file(uint64_t sock_h, uint64_t file_h, uint64_t len_bytes);
void bm_net_close(uint64_t sock_h);
uint64_t bm_net_udp_open(uint16_t bind_port);
int32_t bm_net_udp_bcast(uint64_t udp_h, uint16_t port, const uint8_t *buf, uint32_t len);
int32_t bm_net_udp_recv(uint64_t udp_h, uint8_t *buf, uint32_t cap, uint32_t *out_ip_be);

#ifdef __cplusplus
}
#endif

#endif // BM_PLATFORM_H
