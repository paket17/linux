/*
 * pipa-slot-switch — A/B slot switcher for Xiaomi Pad 6 (pipa).
 *
 * Does the same 3 things as `fastboot --set-active`:
 *   1. On /dev/sde: swaps TYPE_GUIDs for all *_a <-> *_b pairs and updates AB flags.
 *   2. On /dev/sdb (xbl_a) and /dev/sdc (xbl_b): updates AB flags.
 *   3. Switches UFS bBootLunEn (1 = slot a, 2 = slot b) with read-back check.
 *
 * Works on both mainline Linux (/dev/sd*, /dev/bsg/ufs-bsg0)
 * and Android (/dev/block/sd*, /dev/sg1).
 *
 * Build static ARM64 binary:
 *   aarch64-linux-gnu-gcc -O2 -Wall -Wextra -static -o pipa-slot-switch pipa-slot-switch.c
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/bsg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define BLOCK_SIZE          4096
#define MAX_PARTS           128
#define GPT_ENTRY_SIZE      128
#define FLAG_OFFSET         54

#define FLAG_INACTIVE       0x00
#define FLAG_ACTIVE         0x04
#define FLAG_BOOT_INACTIVE  0x32
#define FLAG_BOOT_ACTIVE    0x37

/* UFS legacy ioctl (Qualcomm Android 4.19 kernels) */
#define UFS_IOCTL_QUERY              0x5388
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
#define SG_IO                          0x2285
#define BSG_PROTOCOL_SCSI              0
#define BSG_SUB_PROTOCOL_SCSI_TRANSPORT 2
#define UPIU_TRANSACTION_QUERY_REQ     0x16
#define UPIU_QUERY_FUNC_READ           0x01
#define UPIU_QUERY_FUNC_WRITE          0x81

struct gpt_disk {
    const char *path;
    int fd;
    uint8_t hdr[BLOCK_SIZE];
    uint8_t bak_hdr[BLOCK_SIZE];
    uint32_t hdr_size;
    uint32_t bak_hdr_size;
    uint32_t num_parts;
    uint32_t part_size;
    uint64_t bak_lba;
    uint64_t bak_part_lba;
    uint8_t *entries;
    size_t entries_len;
};

struct ab_pair {
    int idx_a;
    int idx_b;
    int is_boot;
};

/* --- Small byte helpers --- */

static uint32_t crc32_calc(const uint8_t *data, size_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; bit++) {
            uint32_t mask = -(crc & 1u);
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

static uint16_t read_u16_le(const uint8_t *p) {
    return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t read_u32_le(const uint8_t *p) {
    return (uint32_t)p[0]
         | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16)
         | ((uint32_t)p[3] << 24);
}

static uint64_t read_u64_le(const uint8_t *p) {
    return (uint64_t)read_u32_le(p) | ((uint64_t)read_u32_le(p + 4) << 32);
}

static void write_u32_le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)((v >> 24) & 0xFF);
}

static uint32_t read_u32_be(const uint8_t *p) {
    return ((uint32_t)p[0] << 24)
         | ((uint32_t)p[1] << 16)
         | ((uint32_t)p[2] << 8)
         | (uint32_t)p[3];
}

static void write_u32_be(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)((v >> 24) & 0xFF);
    p[1] = (uint8_t)((v >> 16) & 0xFF);
    p[2] = (uint8_t)((v >> 8) & 0xFF);
    p[3] = (uint8_t)(v & 0xFF);
}

static const char *find_device(const char *android_path, const char *linux_path) {
    if (access(android_path, F_OK) == 0) {
        return android_path;
    }
    if (access(linux_path, F_OK) == 0) {
        return linux_path;
    }
    return NULL;
}

/* --- UFS bBootLunEn helpers --- */

static int read_sysfs_boot_lun(void) {
    const char *paths[] = {
        "/sys/devices/platform/soc/1d84000.ufshc/attributes/boot_lun_enabled",
        "/sys/devices/platform/soc@0/1d84000.ufshc/attributes/boot_lun_enabled",
        NULL
    };

    for (int i = 0; paths[i] != NULL; i++) {
        FILE *f = fopen(paths[i], "r");
        if (!f) {
            continue;
        }
        unsigned int val = 0;
        int ok = (fscanf(f, "%x", &val) == 1);
        fclose(f);
        if (ok) {
            return (int)val;
        }
    }
    return -1;
}

static int ufs_query_bsg(int value, int is_write) {
    uint8_t req[36];
    uint8_t rep[40];
    memset(req, 0, sizeof(req));
    memset(rep, 0, sizeof(rep));

    write_u32_le(req, UPIU_TRANSACTION_QUERY_REQ);
    req[4 + 0] = UPIU_TRANSACTION_QUERY_REQ;
    req[4 + 5] = is_write ? UPIU_QUERY_FUNC_WRITE : UPIU_QUERY_FUNC_READ;
    req[16 + 0] = is_write ? UPIU_QUERY_OPCODE_WRITE_ATTR : UPIU_QUERY_OPCODE_READ_ATTR;
    req[16 + 1] = QUERY_ATTR_IDN_BOOT_LU_EN;
    write_u32_be(req + 16 + 8, is_write ? (uint32_t)value : 0);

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
    if (fd < 0) {
        return -errno;
    }

    int rc = ioctl(fd, SG_IO, &io);
    int saved_err = errno;
    close(fd);
    if (rc < 0) {
        return -saved_err;
    }

    int32_t result = (int32_t)read_u32_le(rep);
    uint8_t status = rep[8 + 6];
    if (result != 0 || status != 0) {
        fprintf(stderr, "ufs-bsg error: result=%d, status=0x%02x\n", result, status);
        return -EIO;
    }
    return (int)read_u32_be(rep + 28);
}

static int ufs_query_sg(int value, int is_write) {
    const char *devs[] = { "/dev/sg1", "/dev/sg0", "/dev/sg3", "/dev/sg2", NULL };
    uint8_t buf[sizeof(struct ufs_ioctl_query_data) + 4];
    int last_err = -ENOENT;

    for (int i = 0; devs[i] != NULL; i++) {
        if (access(devs[i], F_OK) != 0) {
            continue;
        }

        memset(buf, 0, sizeof(buf));
        struct ufs_ioctl_query_data *q = (struct ufs_ioctl_query_data *)buf;
        q->opcode = is_write ? UPIU_QUERY_OPCODE_WRITE_ATTR : UPIU_QUERY_OPCODE_READ_ATTR;
        q->idn = QUERY_ATTR_IDN_BOOT_LU_EN;
        q->buf_size = 4;
        if (is_write) {
            q->buffer[0] = (uint8_t)value;
        }

        int fd = open(devs[i], O_RDWR);
        if (fd < 0) {
            last_err = -errno;
            continue;
        }
        int rc = ioctl(fd, UFS_IOCTL_QUERY, q);
        int saved_err = errno;
        close(fd);

        if (rc != 0) {
            last_err = -saved_err;
            continue;
        }
        if (is_write) {
            return value;
        }

        int got = (int)q->buffer[0];
        if (got != 1 && got != 2) {
            got = (int)read_u32_be(q->buffer);
        }
        if (got == 1 || got == 2) {
            return got;
        }
    }
    return last_err;
}

static int get_boot_lun(void) {
    if (access("/dev/bsg/ufs-bsg0", F_OK) == 0) {
        return ufs_query_bsg(0, 0);
    }
    int from_sysfs = read_sysfs_boot_lun();
    if (from_sysfs == 1 || from_sysfs == 2) {
        return from_sysfs;
    }
    return ufs_query_sg(0, 0);
}

static int set_boot_lun(int target_lun) {
    if (access("/dev/bsg/ufs-bsg0", F_OK) == 0) {
        int rc = ufs_query_bsg(target_lun, 1);
        if (rc < 0) {
            return rc;
        }
        int actual = ufs_query_bsg(0, 0);
        return (actual == target_lun) ? actual : -EIO;
    }

    int rc = ufs_query_sg(target_lun, 1);
    if (rc < 0) {
        return rc;
    }

    int actual = read_sysfs_boot_lun();
    if (actual < 0) {
        actual = ufs_query_sg(0, 0);
    }
    if (actual != target_lun) {
        fprintf(stderr, "bBootLunEn mismatch: expected %d, got %d\n", target_lun, actual);
        return -EIO;
    }
    return actual;
}

/* --- GPT helpers --- */

static uint32_t header_crc(const uint8_t *hdr, uint32_t hdr_size) {
    uint8_t copy[BLOCK_SIZE];
    memcpy(copy, hdr, hdr_size);
    write_u32_le(copy + 16, 0);
    return crc32_calc(copy, hdr_size);
}

static void update_header_crcs(uint8_t *hdr, uint32_t hdr_size, uint32_t entries_crc) {
    write_u32_le(hdr + 88, entries_crc);
    write_u32_le(hdr + 16, 0);
    write_u32_le(hdr + 16, crc32_calc(hdr, hdr_size));
}

static int gpt_open(struct gpt_disk *disk, const char *path, int writable) {
    memset(disk, 0, sizeof(*disk));
    disk->path = path;
    disk->fd = open(path, writable ? (O_RDWR | O_SYNC) : O_RDONLY);
    if (disk->fd < 0) {
        perror(path);
        return -1;
    }

    off_t size = lseek(disk->fd, 0, SEEK_END);
    if (size < 8 * BLOCK_SIZE) {
        fprintf(stderr, "Device too small: %s\n", path);
        goto fail;
    }
    uint64_t total_lbas = (uint64_t)size / BLOCK_SIZE;

    if (pread(disk->fd, disk->hdr, BLOCK_SIZE, BLOCK_SIZE) != BLOCK_SIZE) {
        perror("read primary header");
        goto fail;
    }
    if (memcmp(disk->hdr, "EFI PART", 8) != 0) {
        fprintf(stderr, "Invalid GPT signature on %s\n", path);
        goto fail;
    }

    disk->hdr_size = read_u32_le(disk->hdr + 12);
    disk->bak_lba = read_u64_le(disk->hdr + 32);
    disk->num_parts = read_u32_le(disk->hdr + 80);
    disk->part_size = read_u32_le(disk->hdr + 84);
    uint32_t entries_crc = read_u32_le(disk->hdr + 88);

    if (disk->part_size != GPT_ENTRY_SIZE ||
        disk->num_parts > MAX_PARTS ||
        disk->bak_lba != total_lbas - 1) {
        fprintf(stderr, "Unexpected GPT layout on %s\n", path);
        goto fail;
    }
    if (header_crc(disk->hdr, disk->hdr_size) != read_u32_le(disk->hdr + 16)) {
        fprintf(stderr, "Primary header CRC mismatch on %s\n", path);
        goto fail;
    }

    disk->entries_len = (size_t)disk->num_parts * disk->part_size;
    disk->entries = calloc(1, disk->entries_len);
    if (!disk->entries) {
        goto fail;
    }
    if (pread(disk->fd, disk->entries, disk->entries_len, 2 * BLOCK_SIZE) != (ssize_t)disk->entries_len) {
        perror("read primary entries");
        goto fail;
    }
    if (crc32_calc(disk->entries, disk->entries_len) != entries_crc) {
        fprintf(stderr, "Primary entries CRC mismatch on %s\n", path);
        goto fail;
    }

    if (pread(disk->fd, disk->bak_hdr, BLOCK_SIZE, (off_t)(disk->bak_lba * BLOCK_SIZE)) != BLOCK_SIZE) {
        perror("read backup header");
        goto fail;
    }
    disk->bak_hdr_size = read_u32_le(disk->bak_hdr + 12);
    disk->bak_part_lba = read_u64_le(disk->bak_hdr + 72);

    if (memcmp(disk->bak_hdr, "EFI PART", 8) != 0 ||
        read_u64_le(disk->bak_hdr + 24) != disk->bak_lba ||
        read_u32_le(disk->bak_hdr + 88) != entries_crc ||
        header_crc(disk->bak_hdr, disk->bak_hdr_size) != read_u32_le(disk->bak_hdr + 16)) {
        fprintf(stderr, "Backup GPT mismatch on %s\n", path);
        goto fail;
    }
    return 0;

fail:
    free(disk->entries);
    close(disk->fd);
    disk->entries = NULL;
    disk->fd = -1;
    return -1;
}

static void gpt_close(struct gpt_disk *disk) {
    free(disk->entries);
    disk->entries = NULL;
    if (disk->fd >= 0) {
        close(disk->fd);
        disk->fd = -1;
    }
}

static int gpt_save(struct gpt_disk *disk) {
    uint32_t entries_crc = crc32_calc(disk->entries, disk->entries_len);
    update_header_crcs(disk->hdr, disk->hdr_size, entries_crc);
    update_header_crcs(disk->bak_hdr, disk->bak_hdr_size, entries_crc);

    if (pwrite(disk->fd, disk->entries, disk->entries_len, 2 * BLOCK_SIZE) != (ssize_t)disk->entries_len ||
        pwrite(disk->fd, disk->hdr, BLOCK_SIZE, BLOCK_SIZE) != BLOCK_SIZE ||
        pwrite(disk->fd, disk->entries, disk->entries_len, (off_t)(disk->bak_part_lba * BLOCK_SIZE)) != (ssize_t)disk->entries_len ||
        pwrite(disk->fd, disk->bak_hdr, BLOCK_SIZE, (off_t)(disk->bak_lba * BLOCK_SIZE)) != BLOCK_SIZE) {
        perror("write GPT");
        return -1;
    }
    fsync(disk->fd);

    /* Read back both entry tables to verify the write */
    uint8_t *check = malloc(disk->entries_len);
    if (!check) {
        return -1;
    }
    int ok = pread(disk->fd, check, disk->entries_len, 2 * BLOCK_SIZE) == (ssize_t)disk->entries_len &&
             memcmp(check, disk->entries, disk->entries_len) == 0 &&
             pread(disk->fd, check, disk->entries_len, (off_t)(disk->bak_part_lba * BLOCK_SIZE)) == (ssize_t)disk->entries_len &&
             memcmp(check, disk->entries, disk->entries_len) == 0;
    free(check);

    if (!ok) {
        fprintf(stderr, "Read-back verification failed on %s\n", disk->path);
        return -1;
    }
    return 0;
}

static uint8_t *gpt_entry(struct gpt_disk *disk, int index) {
    return disk->entries + (size_t)index * disk->part_size;
}

static int entry_is_empty(const uint8_t *entry) {
    for (int i = 0; i < 16; i++) {
        if (entry[i] != 0) {
            return 0;
        }
    }
    return 1;
}

static void entry_name(const uint8_t *entry, char out[40]) {
    int k = 0;
    for (int i = 0; i < 36 && k < 39; i++) {
        uint16_t ch = read_u16_le(entry + 56 + i * 2);
        if (ch == 0) {
            break;
        }
        out[k++] = (ch < 128) ? (char)ch : '?';
    }
    out[k] = '\0';
}

static void swap_type_guid(struct gpt_disk *disk, int idx_a, int idx_b) {
    uint8_t *a = gpt_entry(disk, idx_a);
    uint8_t *b = gpt_entry(disk, idx_b);
    uint8_t tmp[16];
    memcpy(tmp, a, 16);
    memcpy(a, b, 16);
    memcpy(b, tmp, 16);
}

static int find_ab_pairs(struct gpt_disk *disk, struct ab_pair *pairs) {
    char names[MAX_PARTS][40];
    for (uint32_t i = 0; i < disk->num_parts; i++) {
        uint8_t *e = gpt_entry(disk, (int)i);
        if (entry_is_empty(e)) {
            names[i][0] = '\0';
        } else {
            entry_name(e, names[i]);
        }
    }

    int count = 0;
    for (uint32_t i = 0; i < disk->num_parts; i++) {
        size_t len = strlen(names[i]);
        if (len <= 2 || names[i][len - 2] != '_' || names[i][len - 1] != 'a') {
            continue;
        }

        char partner[40];
        memcpy(partner, names[i], len - 1);
        partner[len - 1] = 'b';
        partner[len] = '\0';

        for (uint32_t j = 0; j < disk->num_parts; j++) {
            if (strcmp(names[j], partner) == 0) {
                pairs[count].idx_a = (int)i;
                pairs[count].idx_b = (int)j;
                pairs[count].is_boot = (strcmp(names[i], "boot_a") == 0);
                count++;
                break;
            }
        }
    }
    return count;
}

static void set_xbl_flags(struct gpt_disk *disk, int active) {
    uint8_t flag = active ? FLAG_ACTIVE : FLAG_INACTIVE;
    for (uint32_t i = 0; i < disk->num_parts; i++) {
        uint8_t *e = gpt_entry(disk, (int)i);
        if (!entry_is_empty(e)) {
            e[FLAG_OFFSET] = flag;
        }
    }
}

/* --- Main --- */

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <status|a|b> [--dry-run]\n", argv[0]);
        return 1;
    }

    const char *cmd = argv[1];
    int status_only = (strcmp(cmd, "status") == 0);
    int dry_run = (argc >= 3 && strcmp(argv[2], "--dry-run") == 0);
    char target = 0;

    if (!status_only) {
        if (strcmp(cmd, "a") == 0 || strcmp(cmd, "b") == 0) {
            target = cmd[0];
        } else {
            fprintf(stderr, "Invalid argument: %s (expected status, a, or b)\n", cmd);
            return 1;
        }
    }

    const char *dev_b = find_device("/dev/block/sdb", "/dev/sdb");
    const char *dev_c = find_device("/dev/block/sdc", "/dev/sdc");
    const char *dev_e = find_device("/dev/block/sde", "/dev/sde");
    if (!dev_b || !dev_c || !dev_e) {
        fprintf(stderr, "Could not find sdb/sdc/sde block devices\n");
        return 1;
    }

    int cur_lun = get_boot_lun();
    printf("bBootLunEn: %d\n", cur_lun);

    int writable = (!status_only && !dry_run);
    struct gpt_disk sdb, sdc, sde;
    if (gpt_open(&sde, dev_e, writable) != 0) {
        return 1;
    }
    if (gpt_open(&sdb, dev_b, writable) != 0) {
        gpt_close(&sde);
        return 1;
    }
    if (gpt_open(&sdc, dev_c, writable) != 0) {
        gpt_close(&sdb);
        gpt_close(&sde);
        return 1;
    }

    int exit_code = 1;
    struct ab_pair pairs[MAX_PARTS];
    int num_pairs = find_ab_pairs(&sde, pairs);
    int boot_idx = -1;
    for (int i = 0; i < num_pairs; i++) {
        if (pairs[i].is_boot) {
            boot_idx = i;
            break;
        }
    }
    if (boot_idx < 0 || num_pairs < 20) {
        fprintf(stderr, "Unexpected A/B layout: %d pairs found\n", num_pairs);
        goto cleanup;
    }

    uint8_t flag_a = gpt_entry(&sde, pairs[boot_idx].idx_a)[FLAG_OFFSET];
    uint8_t flag_b = gpt_entry(&sde, pairs[boot_idx].idx_b)[FLAG_OFFSET];
    printf("sde: %d A/B pairs, boot_a=0x%02x boot_b=0x%02x, xbl_a=0x%02x xbl_b=0x%02x\n",
           num_pairs, flag_a, flag_b,
           gpt_entry(&sdb, 0)[FLAG_OFFSET],
           gpt_entry(&sdc, 0)[FLAG_OFFSET]);

    if (status_only) {
        const char *active = (flag_a & FLAG_ACTIVE) ? "a" : ((flag_b & FLAG_ACTIVE) ? "b" : "unknown");
        printf("Active slot: %s\n", active);
        exit_code = 0;
        goto cleanup;
    }

    int want_lun = (target == 'a') ? 1 : 2;
    int already_active = (((target == 'a') ? flag_a : flag_b) & FLAG_ACTIVE) != 0;
    printf("Target: slot %c (bBootLunEn %d -> %d, already_active=%d)\n",
           target, cur_lun, want_lun, already_active);

    if (!already_active) {
        for (int i = 0; i < num_pairs; i++) {
            swap_type_guid(&sde, pairs[i].idx_a, pairs[i].idx_b);
        }
    }

    for (int i = 0; i < num_pairs; i++) {
        int idx_target = (target == 'a') ? pairs[i].idx_a : pairs[i].idx_b;
        int idx_other  = (target == 'a') ? pairs[i].idx_b : pairs[i].idx_a;

        if (pairs[i].is_boot) {
            gpt_entry(&sde, idx_target)[FLAG_OFFSET] = FLAG_BOOT_ACTIVE;
            gpt_entry(&sde, idx_other)[FLAG_OFFSET]  = FLAG_BOOT_INACTIVE;
        } else {
            gpt_entry(&sde, idx_target)[FLAG_OFFSET] = FLAG_ACTIVE;
            gpt_entry(&sde, idx_other)[FLAG_OFFSET]  = FLAG_INACTIVE;
        }
    }

    set_xbl_flags(&sdb, target == 'a');
    set_xbl_flags(&sdc, target == 'b');

    if (dry_run) {
        printf("Dry run OK — nothing written.\n");
        exit_code = 0;
        goto cleanup;
    }

    if (gpt_save(&sdb) != 0 || gpt_save(&sdc) != 0 || gpt_save(&sde) != 0) {
        goto cleanup;
    }
    if (set_boot_lun(want_lun) != want_lun) {
        fprintf(stderr, "ERROR: GPT updated, but switching bBootLunEn failed.\n");
        goto cleanup;
    }

    printf("Switched active slot to '%c' (bBootLunEn=%d).\n", target, want_lun);
    exit_code = 0;

cleanup:
    gpt_close(&sdc);
    gpt_close(&sdb);
    gpt_close(&sde);
    return exit_code;
}
