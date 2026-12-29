/*
 * pipa-slot-switch — Exact A/B slot switcher for Xiaomi Pad 6 (pipa).
 *
 * Works identically on:
 *   - Mainline Linux (/dev/sdb, /dev/sdc, /dev/sde, /dev/bsg/ufs-bsg0 via SG_IO)
 *   - Android (/dev/block/sdb, /dev/block/sdc, /dev/block/sde, /dev/sg1 via UFS_IOCTL_QUERY)
 *
 * Matches real fastboot --set-active behavior verified on hardware:
 *   1. /dev/sde: swaps TYPE_GUID (bytes 0..15) for all *_a <-> *_b pairs by base name
 *      and updates AB_FLAG (byte 54): boot_<target>=0x37, boot_<other>=0x32,
 *      all other *_<target>=0x04, *_<other>=0x00 (primary + backup GPT + CRCs).
 *   2. /dev/sdb (xbl_a/xbl_config_a) & /dev/sdc (xbl_b/xbl_config_b):
 *      sets AB_FLAG=0x04 on target slot, 0x00 on inactive slot (primary + backup GPT + CRCs).
 *   3. Sets UFS attribute bBootLunEn to 1 (slot a) or 2 (slot b) with read-back verification.
 *
 * Build static ARM64 binary:
 *   aarch64-linux-gnu-gcc -O2 -Wall -static -o pipa-slot-switch pipa-slot-switch.c
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <linux/bsg.h>

#define BS 4096
#define MAX_PARTS 128

/* UFS legacy ioctl (Qualcomm 4.19 Android kernels) */
#define UFS_IOCTL_QUERY 0x5388
#define UPIU_QUERY_OPCODE_READ_ATTR  0x03
#define UPIU_QUERY_OPCODE_WRITE_ATTR 0x04
#define QUERY_ATTR_IDN_BOOT_LU_EN    0x00

struct ufs_ioctl_query_data {
    uint32_t opcode;
    uint8_t  idn;
    uint16_t buf_size;
    uint8_t  buffer[0];
};

/* UFS BSG (mainline Linux kernels) */
#define SG_IO 0x2285
#define BSG_PROTOCOL_SCSI 0
#define BSG_SUB_PROTOCOL_SCSI_TRANSPORT 2
#define UPIU_TRANSACTION_QUERY_REQ 0x16
#define UPIU_QUERY_FUNC_READ  0x01
#define UPIU_QUERY_FUNC_WRITE 0x81

static uint32_t crc32_calc(const uint8_t *data, size_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++) {
            uint32_t mask = -(crc & 1u);
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
static uint64_t rd64(const uint8_t *p) { return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32); }
static void wr32(uint8_t *p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }
static void wr32be(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static uint32_t rd32be(const uint8_t *p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3]; }

static const char *pick_dev(const char *a, const char *b) {
    if (access(a, F_OK) == 0) return a;
    if (access(b, F_OK) == 0) return b;
    return NULL;
}

static int read_sysfs_boot_lun(void) {
    const char *paths[] = {
        "/sys/devices/platform/soc/1d84000.ufshc/attributes/boot_lun_enabled",
        "/sys/devices/platform/soc@0/1d84000.ufshc/attributes/boot_lun_enabled",
        NULL
    };
    for (int i = 0; paths[i]; i++) {
        FILE *f = fopen(paths[i], "r");
        if (f) {
            unsigned int v = 0;
            if (fscanf(f, "%x", &v) == 1) { fclose(f); return (int)v; }
            fclose(f);
        }
    }
    return -1;
}

static int ufs_boot_lun_bsg(int write_val, int is_write) {
    uint8_t req[36], rep[40];
    memset(req, 0, sizeof(req));
    memset(rep, 0, sizeof(rep));
    wr32(req, UPIU_TRANSACTION_QUERY_REQ);
    req[4 + 0] = UPIU_TRANSACTION_QUERY_REQ;
    req[4 + 5] = is_write ? UPIU_QUERY_FUNC_WRITE : UPIU_QUERY_FUNC_READ;
    req[16 + 0] = is_write ? UPIU_QUERY_OPCODE_WRITE_ATTR : UPIU_QUERY_OPCODE_READ_ATTR;
    req[16 + 1] = QUERY_ATTR_IDN_BOOT_LU_EN;
    wr32be(req + 16 + 8, is_write ? (uint32_t)write_val : 0);

    struct sg_io_v4 io;
    memset(&io, 0, sizeof(io));
    io.guard = 'Q';
    io.protocol = BSG_PROTOCOL_SCSI;
    io.subprotocol = BSG_SUB_PROTOCOL_SCSI_TRANSPORT;
    io.request_len = sizeof(req);
    io.request = (uintptr_t)req;
    io.max_response_len = sizeof(rep);
    io.response = (uintptr_t)rep;
    io.timeout = 5000;

    int fd = open("/dev/bsg/ufs-bsg0", O_RDWR);
    if (fd < 0) return -errno;
    int rc = ioctl(fd, SG_IO, &io);
    int saved_err = errno;
    close(fd);
    if (rc < 0) return -saved_err;
    int32_t result = (int32_t)rd32(rep);
    uint8_t resp = rep[8 + 6];
    if (result != 0 || resp != 0) {
        fprintf(stderr, "ufs-bsg error: result=%d resp=0x%02x\n", result, resp);
        return -EIO;
    }
    return (int)rd32be(rep + 28);
}

static int ufs_boot_lun_sg(int write_val, int is_write) {
    uint8_t buf[sizeof(struct ufs_ioctl_query_data) + 4];
    const char *devs[] = { "/dev/sg1", "/dev/sg0", "/dev/sg3", "/dev/sg2", NULL };
    int last_err = -ENOENT;
    for (int i = 0; devs[i]; i++) {
        if (access(devs[i], F_OK) != 0) continue;
        memset(buf, 0, sizeof(buf));
        struct ufs_ioctl_query_data *q = (struct ufs_ioctl_query_data *)buf;
        q->opcode = is_write ? UPIU_QUERY_OPCODE_WRITE_ATTR : UPIU_QUERY_OPCODE_READ_ATTR;
        q->idn = QUERY_ATTR_IDN_BOOT_LU_EN;
        q->buf_size = 4;
        if (is_write) q->buffer[0] = (uint8_t)write_val;
        int fd = open(devs[i], O_RDWR);
        if (fd < 0) { last_err = -errno; continue; }
        int rc = ioctl(fd, UFS_IOCTL_QUERY, q);
        int saved_err = errno;
        close(fd);
        if (rc == 0) {
            if (is_write) return write_val;
            int val = (int)q->buffer[0];
            if (val != 1 && val != 2) val = (int)rd32be(q->buffer);
            if (val == 1 || val == 2) return val;
        } else {
            last_err = -saved_err;
        }
    }
    return last_err;
}

static int ufs_get_boot_lun(void) {
    if (access("/dev/bsg/ufs-bsg0", F_OK) == 0) return ufs_boot_lun_bsg(0, 0);
    int s = read_sysfs_boot_lun();
    if (s == 1 || s == 2) return s;
    return ufs_boot_lun_sg(0, 0);
}

static int ufs_set_boot_lun(int lun) {
    if (access("/dev/bsg/ufs-bsg0", F_OK) == 0) {
        int rc = ufs_boot_lun_bsg(lun, 1);
        if (rc < 0) return rc;
        int got = ufs_boot_lun_bsg(0, 0);
        return (got == lun) ? got : -EIO;
    }
    int rc = ufs_boot_lun_sg(lun, 1);
    if (rc < 0) return rc;
    int got = read_sysfs_boot_lun();
    if (got < 0) got = ufs_boot_lun_sg(0, 0);
    if (got != lun) {
        fprintf(stderr, "bBootLunEn verify failed: want %d got %d\n", lun, got);
        return -EIO;
    }
    return got;
}

struct gpt {
    const char *dev;
    int fd;
    uint8_t hdr[BS], bhdr[BS];
    uint32_t hdr_sz, bhdr_sz, num_parts, part_sz;
    uint64_t bak_lba, bpart_lba;
    uint8_t *entries;
    size_t ent_bytes;
};

static int gpt_open(struct gpt *g, const char *dev, int writable) {
    memset(g, 0, sizeof(*g));
    g->dev = dev;
    g->fd = open(dev, writable ? (O_RDWR | O_SYNC) : O_RDONLY);
    if (g->fd < 0) { perror(dev); return -1; }
    off_t sz = lseek(g->fd, 0, SEEK_END);
    if (sz < 8 * BS) { fprintf(stderr, "Device too small: %s\n", dev); close(g->fd); return -1; }
    uint64_t total_lbas = (uint64_t)sz / BS;

    if (pread(g->fd, g->hdr, BS, 1 * BS) != BS) { perror("pread hdr"); close(g->fd); return -1; }
    if (memcmp(g->hdr, "EFI PART", 8) != 0) { fprintf(stderr, "Bad GPT sig on %s\n", dev); close(g->fd); return -1; }
    g->hdr_sz = rd32(g->hdr + 12);
    uint32_t hdr_crc = rd32(g->hdr + 16);
    uint64_t cur_lba = rd64(g->hdr + 24);
    g->bak_lba = rd64(g->hdr + 32);
    uint64_t part_lba = rd64(g->hdr + 72);
    g->num_parts = rd32(g->hdr + 80);
    g->part_sz = rd32(g->hdr + 84);
    uint32_t part_crc = rd32(g->hdr + 88);
    if (cur_lba != 1 || part_lba != 2 || g->part_sz != 128 || g->num_parts > MAX_PARTS || g->bak_lba != total_lbas - 1) {
        fprintf(stderr, "Unexpected GPT layout on %s\n", dev); close(g->fd); return -1;
    }
    uint8_t hc[BS]; memcpy(hc, g->hdr, g->hdr_sz); wr32(hc + 16, 0);
    if (crc32_calc(hc, g->hdr_sz) != hdr_crc) { fprintf(stderr, "Primary hdr CRC mismatch on %s\n", dev); close(g->fd); return -1; }

    g->ent_bytes = (size_t)g->num_parts * g->part_sz;
    g->entries = calloc(1, g->ent_bytes);
    if (!g->entries) { close(g->fd); return -1; }
    if (pread(g->fd, g->entries, g->ent_bytes, 2 * BS) != (ssize_t)g->ent_bytes) { perror("pread entries"); free(g->entries); close(g->fd); return -1; }
    if (crc32_calc(g->entries, g->ent_bytes) != part_crc) { fprintf(stderr, "Primary entries CRC mismatch on %s\n", dev); free(g->entries); close(g->fd); return -1; }

    if (pread(g->fd, g->bhdr, BS, (off_t)(g->bak_lba * BS)) != BS) { perror("pread bhdr"); free(g->entries); close(g->fd); return -1; }
    g->bhdr_sz = rd32(g->bhdr + 12);
    uint32_t bhdr_crc = rd32(g->bhdr + 16);
    g->bpart_lba = rd64(g->bhdr + 72);
    uint32_t bpart_crc = rd32(g->bhdr + 88);
    if (memcmp(g->bhdr, "EFI PART", 8) != 0 || rd64(g->bhdr + 24) != g->bak_lba || rd64(g->bhdr + 32) != 1 || bpart_crc != part_crc) {
        fprintf(stderr, "Backup GPT mismatch on %s\n", dev); free(g->entries); close(g->fd); return -1;
    }
    uint8_t bc[BS]; memcpy(bc, g->bhdr, g->bhdr_sz); wr32(bc + 16, 0);
    if (crc32_calc(bc, g->bhdr_sz) != bhdr_crc) { fprintf(stderr, "Backup hdr CRC mismatch on %s\n", dev); free(g->entries); close(g->fd); return -1; }
    return 0;
}

static int gpt_write(struct gpt *g) {
    uint32_t pcrc = crc32_calc(g->entries, g->ent_bytes);
    wr32(g->hdr + 88, pcrc); wr32(g->hdr + 16, 0); wr32(g->hdr + 16, crc32_calc(g->hdr, g->hdr_sz));
    wr32(g->bhdr + 88, pcrc); wr32(g->bhdr + 16, 0); wr32(g->bhdr + 16, crc32_calc(g->bhdr, g->bhdr_sz));
    if (pwrite(g->fd, g->entries, g->ent_bytes, 2 * BS) != (ssize_t)g->ent_bytes) return -1;
    if (pwrite(g->fd, g->hdr, BS, 1 * BS) != BS) return -1;
    if (pwrite(g->fd, g->entries, g->ent_bytes, (off_t)(g->bpart_lba * BS)) != (ssize_t)g->ent_bytes) return -1;
    if (pwrite(g->fd, g->bhdr, BS, (off_t)(g->bak_lba * BS)) != BS) return -1;
    fsync(g->fd);
    uint8_t *chk = malloc(g->ent_bytes);
    if (!chk) return -1;
    int ok = (pread(g->fd, chk, g->ent_bytes, 2 * BS) == (ssize_t)g->ent_bytes && memcmp(chk, g->entries, g->ent_bytes) == 0 &&
              pread(g->fd, chk, g->ent_bytes, (off_t)(g->bpart_lba * BS)) == (ssize_t)g->ent_bytes && memcmp(chk, g->entries, g->ent_bytes) == 0);
    free(chk);
    if (!ok) { fprintf(stderr, "Verify failed on %s\n", g->dev); return -1; }
    return 0;
}

static void gpt_close(struct gpt *g) {
    if (g->entries) free(g->entries);
    if (g->fd >= 0) close(g->fd);
}

static void ent_name(const uint8_t *e, char out[40]) {
    int k = 0;
    for (int i = 0; i < 36 && k < 39; i++) {
        uint16_t ch = rd16(e + 56 + i * 2);
        if (ch == 0) break;
        out[k++] = (ch < 128) ? (char)ch : '?';
    }
    out[k] = '\0';
}

static int is_empty(const uint8_t *e) {
    for (int i = 0; i < 16; i++) if (e[i] != 0) return 0;
    return 1;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <status|a|b> [--dry-run]\n", argv[0]);
        return 1;
    }
    const char *cmd = argv[1];
    int dry_run = (argc >= 3 && strcmp(argv[2], "--dry-run") == 0);
    int status_only = (strcmp(cmd, "status") == 0);
    char target = 0;
    if (!status_only) {
        if (strcmp(cmd, "a") == 0) target = 'a';
        else if (strcmp(cmd, "b") == 0) target = 'b';
        else { fprintf(stderr, "Invalid arg: %s\n", cmd); return 1; }
    }

    const char *dev_e = pick_dev("/dev/block/sde", "/dev/sde");
    const char *dev_b = pick_dev("/dev/block/sdb", "/dev/sdb");
    const char *dev_c = pick_dev("/dev/block/sdc", "/dev/sdc");
    if (!dev_e || !dev_b || !dev_c) { fprintf(stderr, "Missing sdb/sdc/sde block devices\n"); return 1; }

    int cur_lun = ufs_get_boot_lun();
    printf("bBootLunEn: %d (devs: %s, %s, %s)\n", cur_lun, dev_b, dev_c, dev_e);

    struct gpt ge, gb, gc;
    int wr = (!status_only && !dry_run);
    if (gpt_open(&ge, dev_e, wr) != 0) return 1;
    if (gpt_open(&gb, dev_b, wr) != 0) { gpt_close(&ge); return 1; }
    if (gpt_open(&gc, dev_c, wr) != 0) { gpt_close(&gb); gpt_close(&ge); return 1; }

    char names[MAX_PARTS][40];
    int idx_a[MAX_PARTS], idx_b[MAX_PARTS], npairs = 0;
    int boot_a = -1, boot_b = -1;
    for (uint32_t i = 0; i < ge.num_parts; i++) {
        uint8_t *e = ge.entries + i * ge.part_sz;
        if (is_empty(e)) { names[i][0] = '\0'; continue; }
        ent_name(e, names[i]);
        if (strcmp(names[i], "boot_a") == 0) boot_a = (int)i;
        if (strcmp(names[i], "boot_b") == 0) boot_b = (int)i;
    }
    for (uint32_t i = 0; i < ge.num_parts; i++) {
        size_t l = strlen(names[i]);
        if (l > 2 && names[i][l - 2] == '_' && names[i][l - 1] == 'a') {
            char bname[40];
            memcpy(bname, names[i], l - 1);
            bname[l - 1] = 'b'; bname[l] = '\0';
            for (uint32_t j = 0; j < ge.num_parts; j++) {
                if (strcmp(names[j], bname) == 0) {
                    idx_a[npairs] = (int)i;
                    idx_b[npairs] = (int)j;
                    npairs++;
                    break;
                }
            }
        }
    }
    if (boot_a < 0 || boot_b < 0 || npairs < 20) {
        fprintf(stderr, "Unexpected A/B layout: npairs=%d\n", npairs);
        goto fail;
    }

    uint8_t fa = ge.entries[boot_a * ge.part_sz + 54];
    uint8_t fb = ge.entries[boot_b * ge.part_sz + 54];
    printf("sde: %d A/B pairs, boot_a=0x%02x boot_b=0x%02x, xbl_a=0x%02x xbl_b=0x%02x\n",
           npairs, fa, fb, gb.entries[54], gc.entries[54]);

    if (status_only) {
        printf("Active slot: %s\n", (fa & 0x04) ? "a" : ((fb & 0x04) ? "b" : "unknown"));
        goto ok;
    }

    int want_lun = (target == 'a') ? 1 : 2;
    uint8_t ft = (target == 'a') ? fa : fb;
    int already_active = (ft & 0x04) != 0;
    printf("Target: %c (bBootLunEn %d -> %d, already_active=%d)\n", target, cur_lun, want_lun, already_active);

    if (!already_active) {
        for (int p = 0; p < npairs; p++) {
            uint8_t *ea = ge.entries + idx_a[p] * ge.part_sz;
            uint8_t *eb = ge.entries + idx_b[p] * ge.part_sz;
            uint8_t tmp[16];
            memcpy(tmp, ea, 16); memcpy(ea, eb, 16); memcpy(eb, tmp, 16);
        }
        printf("  Swapped TYPE_GUIDs for %d pairs\n", npairs);
    }
    for (int p = 0; p < npairs; p++) {
        int it = (target == 'a') ? idx_a[p] : idx_b[p];
        int io = (target == 'a') ? idx_b[p] : idx_a[p];
        if (it == boot_a || it == boot_b) {
            ge.entries[it * ge.part_sz + 54] = 0x37;
            ge.entries[io * ge.part_sz + 54] = 0x32;
        } else {
            ge.entries[it * ge.part_sz + 54] = 0x04;
            ge.entries[io * ge.part_sz + 54] = 0x00;
        }
    }
    for (uint32_t i = 0; i < gb.num_parts; i++) {
        if (!is_empty(gb.entries + i * gb.part_sz)) gb.entries[i * gb.part_sz + 54] = (target == 'a') ? 0x04 : 0x00;
    }
    for (uint32_t i = 0; i < gc.num_parts; i++) {
        if (!is_empty(gc.entries + i * gc.part_sz)) gc.entries[i * gc.part_sz + 54] = (target == 'b') ? 0x04 : 0x00;
    }

    if (dry_run) {
        printf("DRY RUN OK — nothing written.\n");
        goto ok;
    }

    if (gpt_write(&gb) != 0 || gpt_write(&gc) != 0 || gpt_write(&ge) != 0) goto fail;
    int got_lun = ufs_set_boot_lun(want_lun);
    if (got_lun != want_lun) {
        fprintf(stderr, "ERROR: GPT updated but bBootLunEn failed (%d)\n", got_lun);
        goto fail;
    }
    printf("SUCCESS: switched active slot to '%c' (sdb+sdc+sde+bBootLunEn=%d)\n", target, got_lun);

ok:
    gpt_close(&gc); gpt_close(&gb); gpt_close(&ge);
    return 0;
fail:
    gpt_close(&gc); gpt_close(&gb); gpt_close(&ge);
    return 1;
}
