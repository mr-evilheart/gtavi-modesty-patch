/*
 * ModestDresser — PS5 background daemon payload (ModestDresser.elf).
 *
 * Watches for GTA VI (PPSA38500 v01.002.001), waits for story load, allocates
 * RWX memory via ps5debug-NG, injects the base-independent PIC hook into
 * PLAYER_ID, relays HUD/toast notifications to PS5 OS notifications, and hosts
 * the built-in Web Mod Menu on port 7450 (http://<PS5-IP>:7450).
 */
#include <sys/types.h>
#include <sys/proc.h>
#include <sys/user.h>
#include <sys/sysctl.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <sys/time.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <ps5/kernel.h>
#include <ps5/klog.h>
#include <ps5/mdbg.h>

#include "gtavi_offsets.h"
#include "modest_abi.h"
#include "modest_hook_blob.h"

/* ---- PS5 libkernel_web imports ---- */
typedef struct notify_request {
    char reserved[45];
    char message[3075];
} notify_request_t;

typedef struct __attribute__((packed)) app_info {
    uint32_t app_id;       /* +0x00 */
    uint64_t unknown1;     /* +0x04 */
    uint32_t app_type;     /* +0x0c */
    char     title_id[10]; /* +0x10 */
    char     unknown2[0x3c];
} app_info_t;

_Static_assert(offsetof(app_info_t, title_id) == 0x10,
               "app_info_t.title_id must be at offset 0x10");

int sceKernelSendNotificationRequest(int device, const notify_request_t *req, size_t size, int blocking);
int sceKernelSetProcessName(const char *name);
int sceKernelGetAppInfo(pid_t pid, app_info_t *info);

/* ---- ps5debug-NG v1.3.x loopback wire protocol ---- */
#define PACKET_MAGIC      UINT32_C(0xFFAABBCC)
#define CMD_PROC_LIST     UINT32_C(0xBDAA0001)
#define CMD_PROC_READ     UINT32_C(0xBDAA0002)
#define CMD_PROC_WRITE    UINT32_C(0xBDAA0003)
#define CMD_PROC_PROTECT  UINT32_C(0xBDAA0008)
#define CMD_PROC_ALLOC    UINT32_C(0xBDAA000B)
#define WIRE_SUCCESS      UINT32_C(0x80000000)

#define SINGLETON_PORT    7449u
#define WEB_MENU_PORT     7450u
#define BLOCKLIST_PATH    "/data/modest_blocklist.txt"

typedef enum {
    PID_HEALTH_UNKNOWN = 0,
    PID_HEALTH_ALIVE   = 1,
    PID_HEALTH_DEAD    = 2,
} PidHealth;

typedef enum {
    EBOOT_READ_FAIL    = 0,
    EBOOT_SIG_MISMATCH = 1,
    EBOOT_MATCH        = 2,
} EbootCheckResult;

typedef struct {
    uint32_t strict;
    uint32_t radius_m;
    uint32_t male_modest_en;
    uint32_t lucia_mode;
    uint32_t lucia_preset;
    uint32_t anim_mode;
    uint32_t romance_mode;
    uint32_t audio_mute_mode;
    uint32_t parallel_jobs;
    uint32_t block_count;
    uint32_t block_seq;
    CustomBlockEntry block[MODEST_CUSTOM_BLOCK_MAX];
} DaemonConfig;

static DaemonConfig g_cfg = {
    .strict = MODEST_STRICT_CROPS_TANKS,
    .radius_m = 150u,
    .male_modest_en = 1u,
    .lucia_mode = LUCIA_MODE_MODEST_GUARD,
    .lucia_preset = 0u,
    .anim_mode = ANIM_MODE_AUTO,
    .romance_mode = ROMANCE_MODE_PROMPT,
    .audio_mute_mode = AUDIO_MUTE_DIALOGUE,
    .parallel_jobs = 4u,
    .block_count = 0u,
    .block_seq = 0u,
    .block = { { 0 } },
};

static uint8_t g_hook_img[HOOK_IMAGE_SIZE];
static uint32_t g_diag_notified_pid = 0;
static uint32_t g_diag_notified_code = 0;

/* Live session pointers shared with the single-threaded Web Mod Menu */
static uint32_t g_attached_pid = 0;
static uint64_t g_ctrl_addr = 0;
static ModestCtrl g_last_snap;
static bool g_has_snap = false;

static void notify(const char *msg) {
    notify_request_t req;
    memset(&req, 0, sizeof(req));
    snprintf(req.message, sizeof(req.message), "%s", msg);
    sceKernelSendNotificationRequest(0, &req, sizeof(req), 0);
}

static void notify_diag_once(uint32_t pid, uint32_t code, const char *msg) {
    if (g_diag_notified_pid == pid && g_diag_notified_code == code) return;
    g_diag_notified_pid = pid;
    g_diag_notified_code = code;
    notify(msg);
}

static bool send_all(int fd, const void *buf, size_t n) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    while (sent < n) {
        ssize_t r = write(fd, p + sent, n - sent);
        if (r <= 0) {
            if (r < 0 && errno == EINTR) continue;
            return false;
        }
        sent += (size_t)r;
    }
    return true;
}

static bool recv_all(int fd, void *buf, size_t n) {
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;
    while (got < n) {
        ssize_t r = read(fd, p + got, n - got);
        if (r <= 0) {
            if (r < 0 && errno == EINTR) continue;
            return false;
        }
        got += (size_t)r;
    }
    return true;
}

static int dbg_connect(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;

    struct timeval tv;
    tv.tv_sec = 5;
    tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_len = sizeof(sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons(744);
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static bool dbg_send_hdr(int fd, uint32_t cmd, uint32_t body_len) {
    uint32_t hdr[3] = { PACKET_MAGIC, cmd, body_len };
    return send_all(fd, hdr, sizeof(hdr));
}

static bool dbg_status_ok(int fd) {
    uint32_t st = 0;
    return recv_all(fd, &st, 4) && st == WIRE_SUCCESS;
}

static EbootCheckResult check_gtavi_eboot(uint32_t pid);

static int32_t dbg_find_gtavi_pid(void) {
    int fd = dbg_connect();
    if (fd < 0) return -1;
    int32_t cands[32];
    int n_cands = 0;
    if (dbg_send_hdr(fd, CMD_PROC_LIST, 0) && dbg_status_ok(fd)) {
        uint32_t num = 0;
        if (recv_all(fd, &num, 4) && num <= 2048u) {
            for (uint32_t i = 0; i < num; ++i) {
                uint8_t ent[36];
                if (!recv_all(fd, ent, 36)) break;
                ent[31] = 0;
                int32_t pid = 0;
                memcpy(&pid, ent + 32, 4);
                if (pid > 0 && strcmp((const char *)ent, "eboot.bin") == 0 && n_cands < 32) {
                    cands[n_cands++] = pid;
                }
            }
        }
    }
    close(fd);

    EbootCheckResult last_err = EBOOT_READ_FAIL;
    uint32_t last_pid = 0;
    for (int i = n_cands - 1; i >= 0; --i) {
        uint32_t cpid = (uint32_t)cands[i];
        EbootCheckResult r = check_gtavi_eboot(cpid);
        if (r == EBOOT_MATCH) {
            return cands[i];
        }
        if (last_pid == 0) {
            last_pid = cpid;
            last_err = r;
        }
    }
    if (last_pid != 0) {
        if (last_err == EBOOT_READ_FAIL) {
            notify_diag_once(last_pid, 10u,
                             "ModestDresser: eboot.bin found, cannot read 0x0707c550\n"
                             "Use kstuff-ng-p2k to disable ASLR on FW 14.xx");
        } else {
            notify_diag_once(last_pid, 11u,
                             "ModestDresser: eboot.bin signature mismatch\n"
                             "Check ASLR (kstuff-ng-p2k) or GTA VI v01.002.001");
        }
    }
    return -1;
}

static int32_t find_gtavi_pid(void) {
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0 };
    size_t buf_size = 0;
    if (sysctl(mib, 4, NULL, &buf_size, NULL, 0) == 0 && buf_size > 0 && buf_size < (4u << 20)) {
        uint8_t *buf = (uint8_t *)malloc(buf_size);
        if (buf) {
            int32_t matched_ppsa = -1;
            int32_t fallback_eboot = -1;
            bool saw_ppsa = false;
            if (sysctl(mib, 4, buf, &buf_size, NULL, 0) == 0) {
                for (uint8_t *p = buf; p + sizeof(int) <= buf + buf_size; ) {
                    const struct kinfo_proc *ki = (const struct kinfo_proc *)p;
                    if (ki->ki_structsize <= 0) break;
                    if (ki->ki_pid > 0 && strcmp(ki->ki_comm, "eboot.bin") == 0) {
                        uint32_t cpid = (uint32_t)ki->ki_pid;
                        app_info_t info;
                        memset(&info, 0, sizeof(info));
                        if (sceKernelGetAppInfo(ki->ki_pid, &info) == 0 &&
                            strncmp(info.title_id, GTAVI_TITLE_ID, 9) == 0) {
                            saw_ppsa = true;
                            EbootCheckResult r = check_gtavi_eboot(cpid);
                            if (r == EBOOT_MATCH) {
                                matched_ppsa = (int32_t)cpid;
                                break;
                            }
                            if (r == EBOOT_READ_FAIL) {
                                notify_diag_once(cpid, 10u,
                                                 "ModestDresser: PPSA38500 found, cannot read 0x0707c550\n"
                                                 "Use kstuff-ng-p2k to disable ASLR on FW 14.xx");
                            } else {
                                notify_diag_once(cpid, 11u,
                                                 "ModestDresser: PPSA38500 signature mismatch\n"
                                                 "Check ASLR (kstuff-ng-p2k) or GTA VI v01.002.001");
                            }
                        } else if (fallback_eboot < 0 && check_gtavi_eboot(cpid) == EBOOT_MATCH) {
                            fallback_eboot = (int32_t)cpid;
                        }
                    }
                    p += ki->ki_structsize;
                }
            }
            free(buf);
            if (matched_ppsa > 0) return matched_ppsa;
            if (fallback_eboot > 0) return fallback_eboot;
            if (saw_ppsa) return -1;
        }
    }
    return dbg_find_gtavi_pid();
}

static bool dbg_read(uint32_t pid, uint64_t addr, void *out, uint32_t len) {
    int fd = dbg_connect();
    if (fd < 0) return false;
    uint8_t body[16];
    memcpy(body + 0, &pid, 4);
    memcpy(body + 4, &addr, 8);
    memcpy(body + 12, &len, 4);
    bool ok = dbg_send_hdr(fd, CMD_PROC_READ, 16) &&
              send_all(fd, body, 16) &&
              dbg_status_ok(fd) &&
              recv_all(fd, out, len);
    close(fd);
    return ok;
}

static bool dbg_write(uint32_t pid, uint64_t addr, const void *data, uint32_t len) {
    int fd = dbg_connect();
    if (fd < 0) return false;
    uint8_t body[16];
    memcpy(body + 0, &pid, 4);
    memcpy(body + 4, &addr, 8);
    memcpy(body + 12, &len, 4);
    bool ok = dbg_send_hdr(fd, CMD_PROC_WRITE, 16) &&
              send_all(fd, body, 16) &&
              dbg_status_ok(fd) &&
              send_all(fd, data, len) &&
              dbg_status_ok(fd);
    close(fd);
    return ok;
}

static bool dbg_alloc(uint32_t pid, uint64_t len, uint64_t *out_addr) {
    int fd = dbg_connect();
    if (fd < 0) return false;
    uint8_t body[12];
    memcpy(body + 0, &pid, 4);
    memcpy(body + 4, &len, 8);
    uint64_t addr = 0;
    bool ok = dbg_send_hdr(fd, CMD_PROC_ALLOC, 12) &&
              send_all(fd, body, 12) &&
              dbg_status_ok(fd) &&
              recv_all(fd, &addr, 8);
    close(fd);
    if (ok) *out_addr = addr;
    return ok;
}

static bool dbg_protect(uint32_t pid, uint64_t addr, uint64_t len, uint32_t prot) {
    int fd = dbg_connect();
    if (fd < 0) return false;
    uint8_t body[20];
    memcpy(body + 0, &pid, 4);
    memcpy(body + 4, &addr, 8);
    uint32_t len32 = (uint32_t)len;
    memcpy(body + 12, &len32, 4);
    memcpy(body + 16, &prot, 4);
    bool ok = dbg_send_hdr(fd, CMD_PROC_PROTECT, 20) &&
              send_all(fd, body, 20) &&
              dbg_status_ok(fd);
    close(fd);
    return ok;
}

static bool kinfo_is_healthy(const struct kinfo_proc *ki, uint32_t pid) {
    if ((uint32_t)ki->ki_pid != pid) return false;
    if (ki->ki_stat == SZOMB || ki->ki_stat == SSTOP || ki->ki_stat == SIDL) return false;
    if ((ki->ki_flag & P_WEXIT) != 0) return false;
    return true;
}

static PidHealth check_pid_health(uint32_t pid) {
    if (pid == 0) return PID_HEALTH_DEAD;
    const size_t min_sz = offsetof(struct kinfo_proc, ki_comm);

    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PID, (int)pid };
    size_t sz = 0;
    if (sysctl(mib, 4, NULL, &sz, NULL, 0) == 0 && sz >= min_sz && sz < (4u << 20)) {
        uint8_t *buf = (uint8_t *)malloc(sz);
        if (buf) {
            PidHealth res = PID_HEALTH_UNKNOWN;
            if (sysctl(mib, 4, buf, &sz, NULL, 0) == 0 && sz >= min_sz) {
                const struct kinfo_proc *ki = (const struct kinfo_proc *)buf;
                if ((uint32_t)ki->ki_pid == pid) {
                    res = kinfo_is_healthy(ki, pid) ? PID_HEALTH_ALIVE : PID_HEALTH_DEAD;
                }
            }
            free(buf);
            if (res != PID_HEALTH_UNKNOWN) return res;
        }
    }

    int mib_all[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0 };
    sz = 0;
    if (sysctl(mib_all, 4, NULL, &sz, NULL, 0) == 0 && sz > 0 && sz < (4u << 20)) {
        uint8_t *buf = (uint8_t *)malloc(sz);
        if (buf) {
            PidHealth res = PID_HEALTH_UNKNOWN;
            if (sysctl(mib_all, 4, buf, &sz, NULL, 0) == 0) {
                for (uint8_t *p = buf; p + sizeof(int) <= buf + sz; ) {
                    const struct kinfo_proc *ki = (const struct kinfo_proc *)p;
                    if (ki->ki_structsize <= 0) break;
                    if ((uint32_t)ki->ki_pid == pid) {
                        res = kinfo_is_healthy(ki, pid) ? PID_HEALTH_ALIVE : PID_HEALTH_DEAD;
                        break;
                    }
                    p += ki->ki_structsize;
                }
            }
            free(buf);
            return res;
        }
    }
    return PID_HEALTH_UNKNOWN;
}

static bool proc_read(uint32_t pid, uint64_t addr, void *out, uint32_t len) {
    PidHealth h = check_pid_health(pid);
    if (h == PID_HEALTH_DEAD) return false;
    if (dbg_read(pid, addr, out, len)) return true;
    if (h != PID_HEALTH_ALIVE) return false;
    return mdbg_copyout((pid_t)pid, (intptr_t)addr, out, (size_t)len) == 0;
}

static bool proc_write(uint32_t pid, uint64_t addr, const void *data, uint32_t len) {
    PidHealth h = check_pid_health(pid);
    if (h == PID_HEALTH_DEAD) return false;
    if (dbg_write(pid, addr, data, len)) return true;
    if (h != PID_HEALTH_ALIVE) return false;
    return mdbg_copyin((pid_t)pid, data, (intptr_t)addr, (size_t)len) == 0;
}

static bool write_ctrl_u32(uint32_t pid, uint64_t ctrl, size_t off, uint32_t val) {
    return proc_write(pid, ctrl + off, &val, 4u);
}

/* ---- Persistent Custom Blocklist (/data/modest_blocklist.txt) ---- */
static void load_blocklist_file(void) {
    FILE *f = fopen(BLOCKLIST_PATH, "r");
    if (!f) return;
    g_cfg.block_count = 0u;
    char line[128];
    while (fgets(line, sizeof(line), f) && g_cfg.block_count < MODEST_CUSTOM_BLOCK_MAX) {
        unsigned long ih = 0, ch = 0, kind = 0;
        if (sscanf(line, "%lx %lx %lu", &ih, &ch, &kind) == 3 &&
            ih != 0ul && kind >= BLOCK_KIND_TOP && kind <= BLOCK_KIND_FULL) {
            CustomBlockEntry *e = &g_cfg.block[g_cfg.block_count++];
            e->item_hash = (uint32_t)ih;
            e->cat_hash = (uint32_t)ch;
            e->kind = (uint32_t)kind;
            e->flags = 0u;
        }
    }
    fclose(f);
    klog_printf("[ModestDresser] loaded %u custom blocklist items from %s\n",
                g_cfg.block_count, BLOCKLIST_PATH);
}

static void save_blocklist_file(void) {
    FILE *f = fopen(BLOCKLIST_PATH, "w");
    if (!f) return;
    for (uint32_t i = 0u; i < g_cfg.block_count && i < MODEST_CUSTOM_BLOCK_MAX; ++i) {
        fprintf(f, "0x%08x 0x%08x %u\n",
                g_cfg.block[i].item_hash, g_cfg.block[i].cat_hash, g_cfg.block[i].kind);
    }
    fclose(f);
}

static void sync_blocklist_to_game(uint32_t pid, uint64_t ctrl) {
    if (pid == 0u || ctrl == 0u) return;
    g_cfg.block_seq++;
    proc_write(pid, ctrl + offsetof(ModestCtrl, custom_block),
               g_cfg.block, sizeof(g_cfg.block));
    write_ctrl_u32(pid, ctrl, offsetof(ModestCtrl, block_count), g_cfg.block_count);
    write_ctrl_u32(pid, ctrl, offsetof(ModestCtrl, block_seq), g_cfg.block_seq);
}

static void sync_config_to_game(uint32_t pid, uint64_t ctrl) {
    if (pid == 0u || ctrl == 0u) return;
    write_ctrl_u32(pid, ctrl, offsetof(ModestCtrl, strict), g_cfg.strict);
    write_ctrl_u32(pid, ctrl, offsetof(ModestCtrl, radius_sq), g_cfg.radius_m * g_cfg.radius_m);
    write_ctrl_u32(pid, ctrl, offsetof(ModestCtrl, male_modest_en), g_cfg.male_modest_en);
    write_ctrl_u32(pid, ctrl, offsetof(ModestCtrl, lucia_mode), g_cfg.lucia_mode);
    write_ctrl_u32(pid, ctrl, offsetof(ModestCtrl, lucia_preset), g_cfg.lucia_preset);
    write_ctrl_u32(pid, ctrl, offsetof(ModestCtrl, anim_mode), g_cfg.anim_mode);
    write_ctrl_u32(pid, ctrl, offsetof(ModestCtrl, romance_mode), g_cfg.romance_mode);
    write_ctrl_u32(pid, ctrl, offsetof(ModestCtrl, audio_mute_mode), g_cfg.audio_mute_mode);
    write_ctrl_u32(pid, ctrl, offsetof(ModestCtrl, parallel_jobs), g_cfg.parallel_jobs);
    sync_blocklist_to_game(pid, ctrl);
}

static EbootCheckResult check_gtavi_eboot(uint32_t pid) {
    static const uint8_t kSig[11] = {
        0x55, 0x48, 0x89, 0xe5, 0x41, 0x56, 0x53, 0x83, 0x7f, 0x10, 0x00
    };
    uint8_t got[11];
    if (!proc_read(pid, GTAVI_PROLOGUE_ADDR, got, sizeof(got))) {
        return EBOOT_READ_FAIL;
    }
    if (memcmp(got, kSig, sizeof(kSig)) != 0) {
        return EBOOT_SIG_MISMATCH;
    }
    return EBOOT_MATCH;
}

static bool is_valid_heap_ptr(uint64_t p) {
    return p >= 0x400000ULL && p < 0x1000000000000ULL && (p & 7ULL) == 0ULL;
}

static bool is_story_loaded(uint32_t pid) {
    uint32_t is_loading = 1u;
    if (!proc_read(pid, GAME_IS_LOADING_FLAG, &is_loading, 4) || is_loading != 0u) {
        return false;
    }
    uint64_t local = 0, pool = 0;
    if (!proc_read(pid, GAME_LOCAL_PED_POINTER, &local, 8) || !is_valid_heap_ptr(local)) return false;
    if (!proc_read(pid, GAME_PED_POOL, &pool, 8) || !is_valid_heap_ptr(pool)) return false;

    uint64_t model = 0;
    if (!proc_read(pid, local + 0x20u, &model, 8) || !is_valid_heap_ptr(model)) return false;
    uint64_t mhash = 0;
    if (!proc_read(pid, model + 0x60u, &mhash, 8)) return false;
    return (mhash == HASH_JASON || mhash == HASH_LUCIA);
}

static bool attach_or_inject(uint32_t pid, uint64_t *out_ctrl, bool *out_reattached) {
    static const uint8_t kOrigCall[5] = { 0xe8, 0xe1, 0x4a, 0x38, 0xf9 };
    uint8_t cur[5];
    *out_reattached = false;
    if (!proc_read(pid, GTAVI_HOOK_CALL_ADDR, cur, 5)) {
        klog_printf("[ModestDresser] failed to read hook site in pid=%u\n", pid);
        notify_diag_once(pid, 1u, "ModestDresser: failed reading hook site in GTA VI");
        return false;
    }

    uint64_t chain_target = GTAVI_ORIG_CALL_TARGET;

    if (memcmp(cur, kOrigCall, 5) != 0) {
        if (cur[0] != 0xe8) {
            klog_printf("[ModestDresser] unexpected opcode 0x%02x at hook site\n", cur[0]);
            notify_diag_once(pid, 8u, "ModestDresser: unexpected instruction at PLAYER_ID hook site");
            return false;
        }
        int32_t rel = 0;
        memcpy(&rel, cur + 1, 4);
        uint64_t target = (uint64_t)((int64_t)(GTAVI_HOOK_CALL_ADDR + 5) + (int64_t)rel);
        uint32_t magic = 0;
        if (target >= 0x4000ULL && target <= 0x8707c56eULL &&
            proc_read(pid, target + HOOK_CTRL_OFF + offsetof(ModestCtrl, magic), &magic, 4) &&
            magic == MODEST_MAGIC) {
            uint64_t ctrl = target + HOOK_CTRL_OFF;
            write_ctrl_u32(pid, ctrl, offsetof(ModestCtrl, pad_toggle_en), 1u);
            uint32_t cur_mode = 0, cur_seq = 0;
            if (proc_read(pid, ctrl + offsetof(ModestCtrl, mode), &cur_mode, 4) &&
                proc_read(pid, ctrl + offsetof(ModestCtrl, toggle_seq), &cur_seq, 4) &&
                cur_mode == MODEST_MODE_OFF && cur_seq == 0u) {
                write_ctrl_u32(pid, ctrl, offsetof(ModestCtrl, mode), MODEST_MODE_AUTO);
            }
            *out_ctrl = ctrl;
            *out_reattached = true;
            return true;
        }
        chain_target = target;
    }

    uint64_t base = 0;
    if (!dbg_alloc(pid, HOOK_IMAGE_SIZE, &base)) {
        notify_diag_once(pid, 2u, "ModestDresser: ps5debug-NG alloc failed on :744\nEnsure ps5debug-NG v1.3.4+ is running");
        return false;
    }

    int64_t rel_tramp64 = (int64_t)base - (int64_t)(GTAVI_HOOK_CALL_ADDR + 5);
    if (base < 0x4000ULL || rel_tramp64 < -0x80000000LL || rel_tramp64 > 0x7FFFFFFFLL) {
        char msg[160];
        snprintf(msg, sizeof(msg), "ModestDresser: alloc 0x%lx out of 2GB hook range", (unsigned long)base);
        notify_diag_once(pid, 3u, msg);
        return false;
    }

    if (!dbg_protect(pid, base, HOOK_IMAGE_SIZE, 7) &&
        kernel_mprotect((pid_t)pid, (intptr_t)base, HOOK_IMAGE_SIZE, 7) != 0) {
        notify_diag_once(pid, 4u, "ModestDresser: RWX memory protect failed");
        return false;
    }

    memset(g_hook_img, 0, HOOK_IMAGE_SIZE);
    memcpy(g_hook_img, kHookBlob, HOOK_BLOB_LEN);

    uint64_t tick_addr = base + HOOK_TICK_OFF;
    static const uint8_t kTrampCode[16] = {
        0x57,
        0xff, 0x15, 0x09, 0x00, 0x00, 0x00,
        0x5f,
        0xff, 0x25, 0x0a, 0x00, 0x00, 0x00,
        0x90, 0x90
    };
    memcpy(g_hook_img + 0x00, kTrampCode, sizeof(kTrampCode));
    memcpy(g_hook_img + 0x10, &tick_addr, 8);
    memcpy(g_hook_img + 0x18, &chain_target, 8);

    if (!proc_write(pid, base, g_hook_img, HOOK_IMAGE_SIZE)) {
        notify_diag_once(pid, 5u, "ModestDresser: failed writing hook image into GTA VI");
        return false;
    }

    int32_t rel_tramp = (int32_t)rel_tramp64;
    if (!dbg_write(pid, GTAVI_HOOK_CALL_ADDR + 1, &rel_tramp, 4) &&
        !proc_write(pid, GTAVI_HOOK_CALL_ADDR + 1, &rel_tramp, 4)) {
        notify_diag_once(pid, 6u,
                         "ModestDresser: failed patching PLAYER_ID .text\n"
                         "(Check kstuff-ng-p2k 14.xx support)");
        return false;
    }

    uint64_t ctrl = base + HOOK_CTRL_OFF;
    uint32_t ticks = 0;
    for (int i = 0; i < 30; ++i) {
        usleep(100000);
        if (proc_read(pid, ctrl + offsetof(ModestCtrl, ticks), &ticks, 4) && ticks > 0) {
            break;
        }
    }

    uint32_t magic = 0;
    if (!proc_read(pid, ctrl + offsetof(ModestCtrl, magic), &magic, 4) || magic != MODEST_MAGIC) {
        notify_diag_once(pid, 7u, "ModestDresser: hook injected but verify failed");
        return false;
    }

    sync_config_to_game(pid, ctrl);
    if (!write_ctrl_u32(pid, ctrl, offsetof(ModestCtrl, mode), MODEST_MODE_AUTO)) {
        return false;
    }

    klog_printf("[ModestDresser] injected at 0x%lx (ctrl=0x%lx, ticks=%u)\n",
                (unsigned long)base, (unsigned long)ctrl, ticks);
    *out_ctrl = ctrl;
    return true;
}

/* ---- Human-readable category name table for Web Menu Inspect ---- */
static const char *cat_name_for_hash(uint32_t ch) {
    switch (ch) {
        case CAT_HEADS:            return "HEAD";
        case CAT_EYES:             return "EYES";
        case CAT_HAIR_STYLES:      return "HAIR";
        case CAT_WIGS:             return "WIG";
        case CAT_GENDER_BASE:      return "GENDER_BASE";
        case CAT_BRAS:             return "BRA";
        case CAT_SWIMSUITS:        return "SWIMSUIT";
        case CAT_UNDERWEAR:        return "UNDERWEAR";
        case CAT_BODICES:          return "BODICE";
        case CAT_LINGERIE:         return "LINGERIE";
        case CAT_BODYSUIT:         return "BODYSUIT";
        case CAT_TANK_TOPS:        return "TANK_TOP";
        case CAT_SHORTS:           return "SHORTS";
        case CAT_SKIRTS:           return "SKIRT";
        case CAT_TSHIRTS:          return "TSHIRT";
        case CAT_TSHIRT_SINGULAR:  return "TSHIRT";
        case CAT_SHIRTS:           return "SHIRT";
        case CAT_BASE_TOPS:        return "BASE_TOP";
        case CAT_HOODIES:          return "HOODIE";
        case CAT_SWEATSHIRTS:      return "SWEATSHIRT";
        case CAT_JACKETS:          return "JACKET";
        case CAT_COATS:            return "COAT";
        case CAT_VESTS:            return "VEST";
        case CAT_GILETS:           return "GILET";
        case CAT_APRONS:           return "APRON";
        case CAT_WRAPS:            return "WRAP";
        case CAT_PANTS:            return "PANTS";
        case CAT_BASE_BOTTOMS:     return "BASE_BOT";
        case CAT_DRESSES:          return "DRESS";
        case CAT_FULL_BODY:        return "FULL_BODY";
        case CAT_COSTUME:          return "COSTUME";
        case CAT_HATS:             return "HAT";
        case CAT_BANDANAS:         return "BANDANA";
        case CAT_HAIR_ACCESSORIES: return "HAIR_ACC";
        case CAT_MASKS:            return "MASK";
        default:                   return "OTHER";
    }
}

/* ---- Built-in Web Mod Menu (http://<PS5-IP>:7450) ---- */
static const char kHtmlPart1[] =
"<!DOCTYPE html><html lang='en'><head><meta charset='utf-8'>"
"<meta name='viewport' content='width=device-width,initial-scale=1'>"
"<title>ModestDresser v" MODEST_VERSION_STR "</title><style>"
":root{--bg:#0d1117;--card:#161b22;--bd:#30363d;--tx:#e6edf3;--mu:#8b949e;--ac:#2f81f7;--ok:#238636;--dg:#da3633;--wn:#d29922}"
"*{box-sizing:border-box}body{margin:0;padding:14px;background:var(--bg);color:var(--tx);font-family:-apple-system,BlinkMacSystemFont,Segoe UI,Roboto,sans-serif;max-width:860px;margin:auto}"
"h1{font-size:1.35rem;margin:0 0 4px}h2{font-size:1.05rem;margin:0 0 10px;color:#fff}"
".sub{color:var(--mu);font-size:.85rem;margin-bottom:14px}"
".card{background:var(--card);border:1px solid var(--bd);border-radius:12px;padding:14px;margin-bottom:14px}"
".banner{display:flex;justify-content:space-between;align-items:center;gap:10px;flex-wrap:wrap}"
".pill{padding:4px 10px;border-radius:999px;font-size:.8rem;font-weight:600}"
".on{background:#122d1b;color:#3fb950;border:1px solid #238636}"
".off{background:#2d1619;color:#f85149;border:1px solid #da3633}"
".wait{background:#2d2410;color:#e3b341;border:1px solid #9e6a03}"
".grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(125px,1fr));gap:8px;margin-top:10px}"
".stat{background:#0d1117;border:1px solid var(--bd);border-radius:8px;padding:8px;text-align:center}"
".stat b{display:block;font-size:1.1rem}.stat span{font-size:.74rem;color:var(--mu)}"
".row{display:flex;justify-content:space-between;align-items:center;gap:10px;padding:9px 0;border-top:1px solid var(--bd);flex-wrap:wrap}"
".row:first-of-type{border-top:none}.lbl{font-weight:600;font-size:.92rem}.hint{font-size:.76rem;color:var(--mu)}"
".btns{display:flex;gap:6px;flex-wrap:wrap}"
"button{background:#21262d;color:var(--tx);border:1px solid var(--bd);border-radius:8px;padding:7px 12px;font-size:.84rem;font-weight:600;cursor:pointer}"
"button.act{background:var(--ac);border-color:var(--ac);color:#fff}"
"button.big{width:100%;padding:12px;font-size:1rem;margin-top:6px}"
"button.ok{background:var(--ok);border-color:var(--ok);color:#fff}"
"button.dg{background:var(--dg);border-color:var(--dg);color:#fff}"
"button.sm{padding:4px 8px;font-size:.75rem}"
"table{width:100%;border-collapse:collapse;font-size:.8rem;margin-top:8px}"
"th,td{border-bottom:1px solid var(--bd);padding:6px 4px;text-align:left;font-family:ui-monospace,Consolas,monospace}"
"th{color:var(--mu);font-family:inherit}.scroll{overflow-x:auto}"
".tag{display:inline-block;padding:2px 6px;border-radius:6px;font-size:.7rem;font-family:inherit;font-weight:600}"
".t-rev{background:#3d1b1e;color:#ff7b72}.t-mod{background:#122d1b;color:#3fb950}.t-blk{background:#3a2a0a;color:#e3b341}"
"</style></head><body>";

static const char kHtmlPart2[] =
"<div class='card'><div class='banner'><div><h1>ModestDresser v" MODEST_VERSION_STR "</h1>"
"<div class='sub'>Controller: L3+Down = Modest ON/OFF &middot; R3+Left = Blackout / Skip</div></div>"
"<span id='conn' class='pill wait'>Connecting...</span></div>"
"<button id='btnMode' class='big' onclick='toggleMode()'>Loading...</button>"
"<div class='grid'>"
"<div class='stat'><b id='sDressed'>0</b><span>Dressed</span></div>"
"<div class='stat'><b id='sRestored'>0</b><span>Restored</span></div>"
"<div class='stat'><b id='sSnaps'>0</b><span>Saved Outfits</span></div>"
"<div class='stat'><b id='sActive'>0</b><span>Active Jobs</span></div>"
"<div class='stat'><b id='sAnims'>0</b><span>Anims Cleared</span></div>"
"</div></div>"
"<div class='card'><h2>Mod Settings</h2>"
"<div class='row'><div><div class='lbl'>Female Strictness</div><div class='hint'>Default keeps ordinary shorts/skirts; High covers all</div></div>"
"<div class='btns' id='gStrict'><button data-v='1' onclick='setVal(\"strict\",1)'>Strict 1 (Default)</button><button data-v='3' onclick='setVal(\"strict\",3)'>Strict 3 (All)</button></div></div>"
"<div class='row'><div><div class='lbl'>Male &amp; Jason Modesty</div><div class='hint'>Bottoms only (shorts/swim trunks for nude, thong, underwear, shower)</div></div>"
"<div class='btns' id='gMale'><button data-v='1' onclick='setVal(\"male\",1)'>ON</button><button data-v='0' onclick='setVal(\"male\",0)'>OFF</button></div></div>"
"<div class='row'><div><div class='lbl'>Explicit NPC Animations</div><div class='hint'>Twerking / strip / club dancing nearby</div></div>"
"<div class='btns' id='gAnim'><button data-v='2' onclick='setVal(\"anim\",2)'>Auto-Clear</button><button data-v='1' onclick='setVal(\"anim\",1)'>Prompt</button><button data-v='0' onclick='setVal(\"anim\",0)'>OFF</button></div></div>"
"<div class='row'><div><div class='lbl'>Romance Skip (Jason &amp; Lucia)</div><div class='hint'>Skip romantic cutscenes &amp; animations</div></div>"
"<div class='btns' id='gRom'><button data-v='1' onclick='setVal(\"romance\",1)'>Prompt</button><button data-v='2' onclick='setVal(\"romance\",2)'>Auto-Skip</button><button data-v='0' onclick='setVal(\"romance\",0)'>OFF</button></div></div>"
"<div class='row'><div><div class='lbl'>Lucia Modesty</div><div class='hint'>Guard dresses when revealing; Preset keeps full coverage</div></div>"
"<div class='btns' id='gLucia'><button data-v='1' onclick='setVal(\"lucia\",1)'>Guard</button><button data-v='2' onclick='setVal(\"lucia\",2)'>Always Preset</button><button data-v='0' onclick='setVal(\"lucia\",0)'>OFF</button></div></div>"
"<div class='row'><div><div class='lbl'>Blackout Audio</div><div class='hint'>Audio kept when hiding a scene with R3+Left</div></div>"
"<div class='btns' id='gAudio'><button data-v='0' onclick='setVal(\"audio\",0)'>Dialogue Only</button><button data-v='1' onclick='setVal(\"audio\",1)'>Scripted Only</button><button data-v='2' onclick='setVal(\"audio\",2)'>Full Mute</button></div></div>"
"<div class='row'><div><div class='lbl'>Parallel Dress &amp; Restore Speed</div><div class='hint'>Same slot count used for both dressing and restoring</div></div>"
"<div class='btns' id='gJobs'><button data-v='2' onclick='setVal(\"jobs\",2)'>2</button><button data-v='4' onclick='setVal(\"jobs\",4)'>4</button><button data-v='6' onclick='setVal(\"jobs\",6)'>6</button><button data-v='8' onclick='setVal(\"jobs\",8)'>8</button><button data-v='12' onclick='setVal(\"jobs\",12)'>12</button></div></div>"
"<div class='row'><div><div class='lbl'>Scan Radius</div><div class='hint'>Distance around player (150m covers open resorts)</div></div>"
"<div class='btns' id='gRad'><button data-v='60' onclick='setVal(\"radius\",60)'>60m</button><button data-v='90' onclick='setVal(\"radius\",90)'>90m</button><button data-v='120' onclick='setVal(\"radius\",120)'>120m</button><button data-v='150' onclick='setVal(\"radius\",150)'>150m</button><button data-v='200' onclick='setVal(\"radius\",200)'>200m</button></div></div>"
"</div>";

static const char kHtmlPart3[] =
"<div class='card'><div class='banner'><h2>Custom Blocklist (Debug List &mdash; Screenshot to Share)</h2>"
"<div class='btns'><button class='sm' onclick='copyBlk()'>Copy Text</button><button class='sm dg' onclick='clearBlk()'>Clear All</button></div></div>"
"<div class='hint'>Items added below are replaced immediately on all NPCs and saved across PS5 reboots.</div>"
"<div class='scroll'><table><thead><tr><th>Item Hash</th><th>Category</th><th>Replace As</th><th>Action</th></tr></thead>"
"<tbody id='blkBody'><tr><td colspan='4'>No custom items blocked yet.</td></tr></tbody></table></div></div>"
"<div class='card'><div class='banner'><h2>Inspect Nearest NPC (Find Untagged Mesh / Revealing Clothes)</h2>"
"<button class='act' onclick='inspectNpc()'>Inspect Nearest NPC</button></div>"
"<div id='inspInfo' class='hint' style='margin-top:6px'>Stand right next to an NPC wearing an unblocked item and tap Inspect.</div>"
"<div class='scroll'><table><thead><tr><th>Category</th><th>Item Hash</th><th>Variant</th><th>Status</th><th>Add to Debug Blocklist</th></tr></thead>"
"<tbody id='inspBody'><tr><td colspan='5'>Tap Inspect Nearest NPC above.</td></tr></tbody></table></div></div>";

static const char kHtmlPart4[] =
"<script>"
"let st={};const KIND={1:'TOP',2:'BOTTOM',3:'FULL'};"
"function mark(id,val){document.querySelectorAll('#'+id+' button').forEach(b=>b.classList.toggle('act',Number(b.dataset.v)===Number(val)))}"
"async function refresh(){try{const r=await fetch('/api/status');st=await r.json();render();}catch(e){document.getElementById('conn').textContent='Offline';}}"
"function render(){"
"const c=document.getElementById('conn'),bm=document.getElementById('btnMode');"
"if(!st.attached){c.className='pill wait';c.textContent='Waiting for GTA VI Story Mode';bm.className='big';bm.textContent='Waiting for GTA VI...';}"
"else if(st.mode===3){c.className='pill on';c.textContent='Active (PID '+st.pid+')';bm.className='big ok';bm.textContent='Modest Mode: ON (Tap to Turn OFF & Restore)';}"
"else if(st.mode===6){c.className='pill wait';c.textContent='Restoring Outfits...';bm.className='big';bm.textContent='Restoring Original Outfits...';}"
"else{c.className='pill off';c.textContent='Standby (PID '+st.pid+')';bm.className='big dg';bm.textContent='Modest Mode: OFF (Tap to Turn ON)';}"
"document.getElementById('sDressed').textContent=st.dressed_ok||0;"
"document.getElementById('sRestored').textContent=st.restored_ok||0;"
"document.getElementById('sSnaps').textContent=st.snap_count||0;"
"document.getElementById('sActive').textContent=st.active_req||0;"
"document.getElementById('sAnims').textContent=st.anims_cleared||0;"
"mark('gStrict',st.strict);mark('gMale',st.male_modest_en);mark('gAnim',st.anim_mode);"
"mark('gRom',st.romance_mode);mark('gLucia',st.lucia_mode);mark('gAudio',st.audio_mute_mode);"
"mark('gJobs',st.parallel_jobs);mark('gRad',st.radius_m);"
"const tb=document.getElementById('blkBody');const bl=st.blocklist||[];"
"if(!bl.length){tb.innerHTML='<tr><td colspan=\"4\">No custom items blocked yet.</td></tr>';}"
"else{tb.innerHTML=bl.map(x=>`<tr><td>${x.item}</td><td>${x.cat_name} (${x.cat})</td><td><span class='tag t-blk'>${KIND[x.kind]||x.kind}</span></td><td><button class='sm dg' onclick='delBlk(\"${x.item}\")'>Remove</button></td></tr>`).join('');}"
"}"
"async function setVal(k,v){await fetch(`/api/set?key=${k}&val=${v}`);await refresh();}"
"async function toggleMode(){if(!st.attached)return;await setVal('mode',st.mode===3?0:3);}"
"async function inspectNpc(){"
"document.getElementById('inspInfo').textContent='Scanning nearest NPC...';"
"const r=await fetch('/api/inspect');const d=await r.json();"
"if(!d.ok){document.getElementById('inspInfo').textContent=d.err||'Inspect failed';return;}"
"document.getElementById('inspInfo').textContent=`Ped ${d.ped} | Model ${d.model} | Total items: ${d.count}`;"
"const tb=document.getElementById('inspBody');"
"tb.innerHTML=(d.items||[]).map(x=>{"
"let tg='';if(x.flags&32)tg+=\"<span class='tag t-blk'>BLOCKED</span> \";"
"if(x.flags&28)tg+=\"<span class='tag t-rev'>REVEALING</span> \";"
"else if(x.flags&3)tg+=\"<span class='tag t-mod'>MODEST</span>\";"
"return `<tr><td>${x.cat_name}<br><small>${x.cat}</small></td><td>${x.item}</td><td>${x.var}</td><td>${tg||'-'}</td>`+"
"`<td class='btns'><button class='sm' onclick='addBlk(\"${x.item}\",\"${x.cat}\",1)'>+Top</button>`+"
"`<button class='sm' onclick='addBlk(\"${x.item}\",\"${x.cat}\",2)'>+Bot</button>`+"
"`<button class='sm' onclick='addBlk(\"${x.item}\",\"${x.cat}\",3)'>+Full</button></td></tr>`;"
"}).join('');"
"}"
"async function addBlk(it,cat,kind){await fetch(`/api/block_add?item=${it}&cat=${cat}&kind=${kind}`);await refresh();}"
"async function delBlk(it){await fetch(`/api/block_del?item=${it}`);await refresh();}"
"async function clearBlk(){await fetch('/api/block_clear');await refresh();}"
"function copyBlk(){const bl=st.blocklist||[];const t=bl.map(x=>`${x.item} ${x.cat} ${x.cat_name} ${KIND[x.kind]||x.kind}`).join('\\n');"
"if(navigator.clipboard)navigator.clipboard.writeText(t);alert(t||'Blocklist is empty');}"
"refresh();setInterval(refresh,2000);"
"</script></body></html>";

static void http_send(int fd, const char *ctype, const char *body, size_t len) {
    char hdr[256];
    int hlen = snprintf(hdr, sizeof(hdr),
                        "HTTP/1.1 200 OK\r\n"
                        "Content-Type: %s\r\n"
                        "Content-Length: %zu\r\n"
                        "Cache-Control: no-store\r\n"
                        "Connection: close\r\n\r\n",
                        ctype, len);
    if (hlen > 0) {
        send_all(fd, hdr, (size_t)hlen);
        if (len > 0) send_all(fd, body, len);
    }
}

static void http_send_html(int fd) {
    size_t l1 = strlen(kHtmlPart1);
    size_t l2 = strlen(kHtmlPart2);
    size_t l3 = strlen(kHtmlPart3);
    size_t l4 = strlen(kHtmlPart4);
    char hdr[256];
    int hlen = snprintf(hdr, sizeof(hdr),
                        "HTTP/1.1 200 OK\r\n"
                        "Content-Type: text/html; charset=utf-8\r\n"
                        "Content-Length: %zu\r\n"
                        "Cache-Control: no-store\r\n"
                        "Connection: close\r\n\r\n",
                        l1 + l2 + l3 + l4);
    if (hlen > 0) {
        send_all(fd, hdr, (size_t)hlen);
        send_all(fd, kHtmlPart1, l1);
        send_all(fd, kHtmlPart2, l2);
        send_all(fd, kHtmlPart3, l3);
        send_all(fd, kHtmlPart4, l4);
    }
}

static bool query_param(const char *qs, const char *key, char *out, size_t out_sz) {
    if (!qs || !key || !out || out_sz == 0u) return false;
    size_t klen = strlen(key);
    const char *p = qs;
    while (*p) {
        if (strncmp(p, key, klen) == 0 && p[klen] == '=') {
            p += klen + 1;
            size_t n = 0;
            while (p[n] && p[n] != '&' && p[n] != ' ' && n + 1 < out_sz) {
                out[n] = p[n];
                n++;
            }
            out[n] = '\0';
            return true;
        }
        const char *amp = strchr(p, '&');
        if (!amp) break;
        p = amp + 1;
    }
    return false;
}

static uint32_t approx_isqrt(uint32_t v) {
    uint32_t r = 0u;
    while ((r + 1u) * (r + 1u) <= v) r++;
    return r;
}

static void handle_api_status(int fd) {
    static char json[8192];
    ModestCtrl snap;
    bool attached = (g_attached_pid != 0u && g_ctrl_addr != 0u);
    if (attached && dbg_read(g_attached_pid, g_ctrl_addr, &snap, sizeof(snap)) &&
        snap.magic == MODEST_MAGIC) {
        g_last_snap = snap;
        g_has_snap = true;
    } else if (attached && g_has_snap) {
        snap = g_last_snap;
    } else {
        memset(&snap, 0, sizeof(snap));
        snap.strict = g_cfg.strict;
        snap.radius_sq = g_cfg.radius_m * g_cfg.radius_m;
        snap.male_modest_en = g_cfg.male_modest_en;
        snap.lucia_mode = g_cfg.lucia_mode;
        snap.lucia_preset = g_cfg.lucia_preset;
        snap.anim_mode = g_cfg.anim_mode;
        snap.romance_mode = g_cfg.romance_mode;
        snap.audio_mute_mode = g_cfg.audio_mute_mode;
        snap.parallel_jobs = g_cfg.parallel_jobs;
    }

    uint32_t rad_m = approx_isqrt(snap.radius_sq);
    if (rad_m == 0u) rad_m = g_cfg.radius_m;

    int pos = snprintf(json, sizeof(json),
        "{\"attached\":%s,\"pid\":%u,\"version\":\"%s\","
        "\"mode\":%u,\"strict\":%u,\"radius_m\":%u,"
        "\"male_modest_en\":%u,\"lucia_mode\":%u,\"lucia_preset\":%u,"
        "\"anim_mode\":%u,\"romance_mode\":%u,\"audio_mute_mode\":%u,"
        "\"parallel_jobs\":%u,\"ticks\":%u,\"scanned\":%u,"
        "\"skimpy_found\":%u,\"dressed_ok\":%u,\"dressed_fail\":%u,"
        "\"restored_ok\":%u,\"snap_count\":%u,\"active_req\":%u,"
        "\"anims_cleared\":%u,\"last_err\":%u,\"blocklist\":[",
        attached ? "true" : "false", g_attached_pid, MODEST_VERSION_STR,
        snap.mode, snap.strict, rad_m,
        snap.male_modest_en, snap.lucia_mode, snap.lucia_preset,
        snap.anim_mode, snap.romance_mode, snap.audio_mute_mode,
        snap.parallel_jobs, snap.ticks, snap.scanned,
        snap.skimpy_found, snap.dressed_ok, snap.dressed_fail,
        snap.restored_ok, snap.snap_count, snap.active_req,
        snap.anims_cleared, snap.last_err);

    for (uint32_t i = 0u; i < g_cfg.block_count && i < MODEST_CUSTOM_BLOCK_MAX && pos < (int)sizeof(json) - 160; ++i) {
        pos += snprintf(json + pos, sizeof(json) - (size_t)pos,
            "%s{\"item\":\"0x%08x\",\"cat\":\"0x%08x\",\"cat_name\":\"%s\",\"kind\":%u}",
            (i > 0u) ? "," : "",
            g_cfg.block[i].item_hash, g_cfg.block[i].cat_hash,
            cat_name_for_hash(g_cfg.block[i].cat_hash), g_cfg.block[i].kind);
    }
    pos += snprintf(json + pos, sizeof(json) - (size_t)pos, "]}");
    http_send(fd, "application/json", json, (size_t)pos);
}

static void handle_api_set(int fd, const char *qs) {
    char key[32], vals[32];
    if (!query_param(qs, "key", key, sizeof(key)) ||
        !query_param(qs, "val", vals, sizeof(vals))) {
        const char *err = "{\"ok\":false}";
        http_send(fd, "application/json", err, strlen(err));
        return;
    }
    uint32_t val = (uint32_t)strtoul(vals, NULL, 0);
    bool attached = (g_attached_pid != 0u && g_ctrl_addr != 0u);

    if (strcmp(key, "mode") == 0) {
        if (attached) {
            if (val == MODEST_MODE_OFF) {
                uint32_t snaps = 0u;
                proc_read(g_attached_pid, g_ctrl_addr + offsetof(ModestCtrl, snap_count), &snaps, 4u);
                write_ctrl_u32(g_attached_pid, g_ctrl_addr, offsetof(ModestCtrl, mode),
                               snaps > 0u ? MODEST_MODE_RESTORE : MODEST_MODE_OFF);
                notify("Modest Mode: OFF (restoring outfits)");
            } else if (val == MODEST_MODE_AUTO) {
                write_ctrl_u32(g_attached_pid, g_ctrl_addr, offsetof(ModestCtrl, clear_cache), 1u);
                write_ctrl_u32(g_attached_pid, g_ctrl_addr, offsetof(ModestCtrl, mode), MODEST_MODE_AUTO);
                notify("Modest Mode: ON");
            }
        }
    } else if (strcmp(key, "strict") == 0) {
        g_cfg.strict = (val & 3u);
        if (attached) {
            write_ctrl_u32(g_attached_pid, g_ctrl_addr, offsetof(ModestCtrl, strict), g_cfg.strict);
            write_ctrl_u32(g_attached_pid, g_ctrl_addr, offsetof(ModestCtrl, clear_cache), 1u);
        }
    } else if (strcmp(key, "male") == 0) {
        g_cfg.male_modest_en = val ? 1u : 0u;
        if (attached) {
            write_ctrl_u32(g_attached_pid, g_ctrl_addr, offsetof(ModestCtrl, male_modest_en), g_cfg.male_modest_en);
            write_ctrl_u32(g_attached_pid, g_ctrl_addr, offsetof(ModestCtrl, clear_cache), 1u);
        }
    } else if (strcmp(key, "anim") == 0) {
        if (val <= ANIM_MODE_AUTO) {
            g_cfg.anim_mode = val;
            if (attached) write_ctrl_u32(g_attached_pid, g_ctrl_addr, offsetof(ModestCtrl, anim_mode), val);
        }
    } else if (strcmp(key, "romance") == 0) {
        if (val <= ROMANCE_MODE_AUTO) {
            g_cfg.romance_mode = val;
            if (attached) write_ctrl_u32(g_attached_pid, g_ctrl_addr, offsetof(ModestCtrl, romance_mode), val);
        }
    } else if (strcmp(key, "lucia") == 0) {
        if (val <= LUCIA_MODE_ALWAYS_PRESET) {
            g_cfg.lucia_mode = val;
            if (attached) {
                write_ctrl_u32(g_attached_pid, g_ctrl_addr, offsetof(ModestCtrl, lucia_mode), val);
                write_ctrl_u32(g_attached_pid, g_ctrl_addr, offsetof(ModestCtrl, clear_cache), 1u);
            }
        }
    } else if (strcmp(key, "audio") == 0) {
        if (val <= AUDIO_MUTE_FULL) {
            g_cfg.audio_mute_mode = val;
            if (attached) write_ctrl_u32(g_attached_pid, g_ctrl_addr, offsetof(ModestCtrl, audio_mute_mode), val);
        }
    } else if (strcmp(key, "jobs") == 0) {
        if (val < 1u) val = 1u;
        if (val > MODEST_MAX_PARALLEL_JOBS) val = MODEST_MAX_PARALLEL_JOBS;
        g_cfg.parallel_jobs = val;
        if (attached) write_ctrl_u32(g_attached_pid, g_ctrl_addr, offsetof(ModestCtrl, parallel_jobs), val);
    } else if (strcmp(key, "radius") == 0) {
        if (val < 20u) val = 20u;
        if (val > 250u) val = 250u;
        g_cfg.radius_m = val;
        if (attached) {
            write_ctrl_u32(g_attached_pid, g_ctrl_addr, offsetof(ModestCtrl, radius_sq), val * val);
            write_ctrl_u32(g_attached_pid, g_ctrl_addr, offsetof(ModestCtrl, clear_cache), 1u);
        }
    } else if (strcmp(key, "clear_cache") == 0) {
        if (attached) write_ctrl_u32(g_attached_pid, g_ctrl_addr, offsetof(ModestCtrl, clear_cache), 1u);
    }

    const char *ok = "{\"ok\":true}";
    http_send(fd, "application/json", ok, strlen(ok));
}

static void handle_api_inspect(int fd) {
    static char json[12288];
    if (g_attached_pid == 0u || g_ctrl_addr == 0u) {
        const char *err = "{\"ok\":false,\"err\":\"Not attached to GTA VI yet\"}";
        http_send(fd, "application/json", err, strlen(err));
        return;
    }

    uint32_t orig_mode = MODEST_MODE_OFF;
    if (!proc_read(g_attached_pid, g_ctrl_addr + offsetof(ModestCtrl, mode), &orig_mode, 4u)) {
        const char *err = "{\"ok\":false,\"err\":\"Failed reading GTA VI control block\"}";
        http_send(fd, "application/json", err, strlen(err));
        return;
    }

    uint64_t zero64 = 0u;
    uint32_t resume_flag = (orig_mode == MODEST_MODE_AUTO) ? 8u : 0u;
    proc_write(g_attached_pid, g_ctrl_addr + offsetof(ModestCtrl, target_ped), &zero64, 8u);
    write_ctrl_u32(g_attached_pid, g_ctrl_addr, offsetof(ModestCtrl, custom_flags), resume_flag);
    write_ctrl_u32(g_attached_pid, g_ctrl_addr, offsetof(ModestCtrl, mode), MODEST_MODE_SCAN);

    bool done = false;
    for (int i = 0; i < 30; ++i) {
        usleep(50000);
        uint32_t cur_mode = MODEST_MODE_SCAN;
        if (proc_read(g_attached_pid, g_ctrl_addr + offsetof(ModestCtrl, mode), &cur_mode, 4u) &&
            cur_mode != MODEST_MODE_SCAN) {
            done = true;
            break;
        }
    }
    if (!done) {
        write_ctrl_u32(g_attached_pid, g_ctrl_addr, offsetof(ModestCtrl, mode),
                       (resume_flag & 8u) ? MODEST_MODE_AUTO : MODEST_MODE_OFF);
        const char *err = "{\"ok\":false,\"err\":\"Timed out (unpause GTA VI and try again)\"}";
        http_send(fd, "application/json", err, strlen(err));
        return;
    }

    ModestCtrl snap;
    if (!dbg_read(g_attached_pid, g_ctrl_addr, &snap, sizeof(snap))) {
        const char *err = "{\"ok\":false,\"err\":\"Failed reading inspect data\"}";
        http_send(fd, "application/json", err, strlen(err));
        return;
    }

    uint32_t n = snap.diag_count;
    if (n > 48u) n = 48u;
    int pos = snprintf(json, sizeof(json),
        "{\"ok\":true,\"ped\":\"0x%lx\",\"model\":\"0x%lx\",\"count\":%u,\"items\":[",
        (unsigned long)snap.diag_ped, (unsigned long)snap.diag_model, snap.diag_count);
    for (uint32_t i = 0u; i < n && pos < (int)sizeof(json) - 180; ++i) {
        const DiagItem *it = &snap.diag_items[i];
        pos += snprintf(json + pos, sizeof(json) - (size_t)pos,
            "%s{\"item\":\"0x%08x\",\"var\":\"0x%08x\",\"cat\":\"0x%08x\",\"cat_name\":\"%s\",\"flags\":%u}",
            (i > 0u) ? "," : "",
            it->item_hash, it->variant_hash, it->cat_hash,
            cat_name_for_hash(it->cat_hash), it->flags);
    }
    pos += snprintf(json + pos, sizeof(json) - (size_t)pos, "]}");
    http_send(fd, "application/json", json, (size_t)pos);
}

static void handle_api_block_add(int fd, const char *qs) {
    char s_item[32], s_cat[32], s_kind[16];
    if (!query_param(qs, "item", s_item, sizeof(s_item)) ||
        !query_param(qs, "kind", s_kind, sizeof(s_kind))) {
        const char *err = "{\"ok\":false}";
        http_send(fd, "application/json", err, strlen(err));
        return;
    }
    uint32_t ih = (uint32_t)strtoul(s_item, NULL, 0);
    uint32_t ch = query_param(qs, "cat", s_cat, sizeof(s_cat)) ? (uint32_t)strtoul(s_cat, NULL, 0) : 0u;
    uint32_t kind = (uint32_t)strtoul(s_kind, NULL, 0);
    if (ih == 0u || kind < BLOCK_KIND_TOP || kind > BLOCK_KIND_FULL) {
        const char *err = "{\"ok\":false}";
        http_send(fd, "application/json", err, strlen(err));
        return;
    }

    bool updated = false;
    for (uint32_t i = 0u; i < g_cfg.block_count; ++i) {
        if (g_cfg.block[i].item_hash == ih) {
            g_cfg.block[i].cat_hash = ch;
            g_cfg.block[i].kind = kind;
            updated = true;
            break;
        }
    }
    if (!updated && g_cfg.block_count < MODEST_CUSTOM_BLOCK_MAX) {
        CustomBlockEntry *e = &g_cfg.block[g_cfg.block_count++];
        e->item_hash = ih;
        e->cat_hash = ch;
        e->kind = kind;
        e->flags = 0u;
    }

    save_blocklist_file();
    sync_blocklist_to_game(g_attached_pid, g_ctrl_addr);
    const char *ok = "{\"ok\":true}";
    http_send(fd, "application/json", ok, strlen(ok));
}

static void handle_api_block_del(int fd, const char *qs) {
    char s_item[32];
    if (query_param(qs, "item", s_item, sizeof(s_item))) {
        uint32_t ih = (uint32_t)strtoul(s_item, NULL, 0);
        for (uint32_t i = 0u; i < g_cfg.block_count; ++i) {
            if (g_cfg.block[i].item_hash == ih) {
                for (uint32_t j = i + 1u; j < g_cfg.block_count; ++j) {
                    g_cfg.block[j - 1u] = g_cfg.block[j];
                }
                g_cfg.block_count--;
                memset(&g_cfg.block[g_cfg.block_count], 0, sizeof(CustomBlockEntry));
                break;
            }
        }
        save_blocklist_file();
        sync_blocklist_to_game(g_attached_pid, g_ctrl_addr);
    }
    const char *ok = "{\"ok\":true}";
    http_send(fd, "application/json", ok, strlen(ok));
}

static void handle_api_block_clear(int fd) {
    g_cfg.block_count = 0u;
    memset(g_cfg.block, 0, sizeof(g_cfg.block));
    save_blocklist_file();
    sync_blocklist_to_game(g_attached_pid, g_ctrl_addr);
    const char *ok = "{\"ok\":true}";
    http_send(fd, "application/json", ok, strlen(ok));
}

static void handle_http_client(int cfd) {
    struct timeval tv;
    tv.tv_sec = 2;
    tv.tv_usec = 0;
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    char req[1024];
    ssize_t r = read(cfd, req, sizeof(req) - 1u);
    if (r <= 0) return;
    req[r] = '\0';

    char path[256] = { 0 };
    if (sscanf(req, "%*s %255s", path) != 1) return;

    char *qs = strchr(path, '?');
    if (qs) {
        *qs = '\0';
        qs++;
    } else {
        qs = "";
    }

    if (strcmp(path, "/") == 0 || strcmp(path, "/index.html") == 0) {
        http_send_html(cfd);
    } else if (strcmp(path, "/api/status") == 0) {
        handle_api_status(cfd);
    } else if (strcmp(path, "/api/set") == 0) {
        handle_api_set(cfd, qs);
    } else if (strcmp(path, "/api/inspect") == 0) {
        handle_api_inspect(cfd);
    } else if (strcmp(path, "/api/block_add") == 0) {
        handle_api_block_add(cfd, qs);
    } else if (strcmp(path, "/api/block_del") == 0) {
        handle_api_block_del(cfd, qs);
    } else if (strcmp(path, "/api/block_clear") == 0) {
        handle_api_block_clear(cfd);
    } else {
        const char *nf = "HTTP/1.1 404 Not Found\r\nContent-Length: 9\r\nConnection: close\r\n\r\nNot Found";
        send_all(cfd, nf, strlen(nf));
    }
}

static int start_web_menu_server(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_len = sizeof(sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)WEB_MENU_PORT);
    sa.sin_addr.s_addr = htonl(INADDR_ANY);

    if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0 || listen(fd, 8) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static void sleep_serving_http(int http_fd, uint32_t total_ms) {
    if (http_fd < 0) {
        usleep(total_ms * 1000u);
        return;
    }
    uint32_t left = total_ms;
    while (left > 0u) {
        uint32_t slice = (left > 50u) ? 50u : left;
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(http_fd, &rfds);
        struct timeval tv;
        tv.tv_sec = 0;
        tv.tv_usec = (suseconds_t)(slice * 1000u);
        int rv = select(http_fd + 1, &rfds, NULL, NULL, &tv);
        if (rv > 0 && FD_ISSET(http_fd, &rfds)) {
            int cfd = accept(http_fd, NULL, NULL);
            if (cfd >= 0) {
                handle_http_client(cfd);
                close(cfd);
            }
        }
        left -= slice;
    }
}

static int acquire_singleton_lock(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_len = sizeof(sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)SINGLETON_PORT);
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0 || listen(fd, 1) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static void dispatch_toast(uint32_t toast_id, uint32_t mode) {
    switch (toast_id) {
        case TOAST_MODEST_ON:
            notify("Modest Mode: ON");
            break;
        case TOAST_MODEST_OFF:
            notify("Modest Mode: OFF (restoring outfits)");
            break;
        case TOAST_SCENE_SKIP_PROMPT:
            notify("Modest Mode: Mature scene detected\nPress R3 + D-pad Left to skip");
            break;
        case TOAST_SCENE_HIDE_PROMPT:
            notify("Modest Mode: Mature scene detected\nPress R3 + D-pad Left to hide & mute");
            break;
        case TOAST_ANIM_NEARBY_PROMPT:
            notify("Modest Mode: Mature animation nearby\nPress R3 + D-pad Left to clear");
            break;
        case TOAST_SCENE_SKIPPING:
            notify("Modest Mode: Skipping scene...");
            break;
        case TOAST_SCENE_HIDDEN:
            notify("Modest Mode: Scene hidden (dialogue only)\nPress R3 + D-pad Left to reveal");
            break;
        case TOAST_VIEW_RESTORED:
            notify("Modest Mode: View & audio restored");
            break;
        case TOAST_SCENE_ENDED_RESTORED:
            notify("Modest Mode: Scene ended - view restored");
            break;
        case TOAST_ANIMS_CLEARED:
            notify("Modest Mode: Cleared mature animations");
            break;
        case TOAST_MANUAL_HIDDEN:
            notify("Modest Mode: Hidden (dialogue only)\nPress R3 + D-pad Left to reveal");
            break;
        case TOAST_ROMANCE_PROMPT:
            notify("Modest Mode: Romance animation detected\nPress R3 + D-pad Left to skip");
            break;
        case TOAST_ROMANCE_SKIPPED:
            notify("Modest Mode: Skipped romance animation");
            break;
        default:
            notify(mode == MODEST_MODE_AUTO ? "Modest Mode: ON" : "Modest Mode: OFF");
            break;
    }
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    sceKernelSetProcessName("ModestDresser.elf");

    klog_printf("[ModestDresser] v%s starting (pid=%d, fw=0x%x, target=%s %s)\n",
                MODEST_VERSION_STR, (int)getpid(), (unsigned)kernel_get_fw_version(),
                GTAVI_TITLE_ID, GTAVI_GAME_VERSION);

    int lock_fd = acquire_singleton_lock();
    if (lock_fd < 0) {
        notify("ModestDresser: already running");
        return 0;
    }

    load_blocklist_file();
    int http_fd = start_web_menu_server();
    if (http_fd >= 0) {
        klog_printf("[ModestDresser] Web Mod Menu listening on port %u\n", WEB_MENU_PORT);
    }

    notify("ModestDresser v" MODEST_VERSION_STR " ready\n"
           "Web Menu: http://<PS5-IP>:7450\n"
           "L3+Down=Modest | R3+Left=Blackout/Skip");

    uint32_t seen_pid = 0;
    uint32_t ready_polls = 0;
    uint32_t last_toggle_seq = 0;
    ModestCtrl ctrl_snap;

    for (;;) {
        if (g_attached_pid == 0u) {
            int32_t pid = find_gtavi_pid();
            if (pid > 0) {
                if ((uint32_t)pid != seen_pid) {
                    seen_pid = (uint32_t)pid;
                    ready_polls = 0;
                    klog_printf("[ModestDresser] detected GTA VI eboot.bin pid=%u, waiting for story load\n",
                                seen_pid);
                }
                if (is_story_loaded((uint32_t)pid)) {
                    if (++ready_polls < 2u) {
                        sleep_serving_http(http_fd, 1500u);
                        continue;
                    }
                    uint64_t ctrl = 0;
                    bool reattached = false;
                    if (attach_or_inject((uint32_t)pid, &ctrl, &reattached)) {
                        g_attached_pid = (uint32_t)pid;
                        g_ctrl_addr = ctrl;
                        g_diag_notified_pid = 0;
                        g_diag_notified_code = 0;
                        if (reattached) {
                            sync_blocklist_to_game(g_attached_pid, g_ctrl_addr);
                        }
                        uint32_t seq = 0, mode = MODEST_MODE_AUTO;
                        if (proc_read(g_attached_pid, g_ctrl_addr, &ctrl_snap, sizeof(ctrl_snap))) {
                            g_last_snap = ctrl_snap;
                            g_has_snap = true;
                            mode = ctrl_snap.mode;
                            seq = ctrl_snap.toggle_seq;
                            last_toggle_seq = seq;
                        }
                        if (mode == MODEST_MODE_AUTO) {
                            notify("ModestDresser v" MODEST_VERSION_STR " active in GTA VI!\n"
                                   "Web Menu: http://<PS5-IP>:7450\n"
                                   "L3+Down=Modest | R3+Left=Blackout/Skip");
                        } else {
                            notify("ModestDresser v" MODEST_VERSION_STR " attached (Standby)\n"
                                   "Web Menu: :7450 | L3+Down=Resume");
                        }
                        sleep_serving_http(http_fd, 250u);
                        continue;
                    }
                } else {
                    ready_polls = 0;
                }
            } else {
                seen_pid = 0;
                ready_polls = 0;
            }
            sleep_serving_http(http_fd, 1500u);
        } else {
            if (check_pid_health(g_attached_pid) == PID_HEALTH_DEAD ||
                !dbg_read(g_attached_pid, g_ctrl_addr, &ctrl_snap, sizeof(ctrl_snap))) {
                klog_printf("[ModestDresser] detached from pid=%u (game exited or stopped)\n", g_attached_pid);
                g_attached_pid = 0u;
                g_ctrl_addr = 0u;
                g_has_snap = false;
                sleep_serving_http(http_fd, 1500u);
                continue;
            }
            if (ctrl_snap.magic != MODEST_MAGIC) {
                g_attached_pid = 0u;
                g_ctrl_addr = 0u;
                g_has_snap = false;
                sleep_serving_http(http_fd, 1500u);
                continue;
            }
            g_last_snap = ctrl_snap;
            g_has_snap = true;
            uint32_t seq = ctrl_snap.toggle_seq;
            if (seq != last_toggle_seq) {
                uint32_t mode = ctrl_snap.mode;
                uint32_t toast_id = ctrl_snap.last_toast_id;
                last_toggle_seq = seq;
                dispatch_toast(toast_id, mode);
            }
            sleep_serving_http(http_fd, 250u);
        }
    }

    if (http_fd >= 0) close(http_fd);
    close(lock_fd);
    return 0;
}
