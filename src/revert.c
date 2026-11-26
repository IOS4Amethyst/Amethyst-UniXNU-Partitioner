/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Undo a split without its plan bundle.
 *
 * revert reads the GPT on the disk, checks it is a layout this tool created
 * (userdata followed only by a Linux-typed unixnu), removes the unixnu entry
 * and extends userdata back to the last usable LBA (or to the end of unixnu
 * with --keep-gap). Only the two GPT copies are written: backup first, then
 * primary, each read back. An interrupted revert is finished by running it
 * again, which repairs whichever copy is torn.
 *
 * grow runs after a reboot, once the kernel and the decrypted /data mapping
 * see the larger userdata. It unmounts /data and runs a bundled resize.f2fs on
 * the decrypted device. The kernel's F2FS_IOC_RESIZE_FS can only shrink.
 */
#include "common.h"
#include <sys/wait.h>
#include <linux/fs.h>

static int pwrite_full(int fd, const uint8_t *buf, size_t len, off_t off)
{
    size_t done = 0;
    while (done < len) {
        ssize_t n = pwrite(fd, buf + done, len - done, off + (off_t)done);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return -1;
        done += (size_t)n;
    }
    return fsync(fd);
}

static int pread_full(int fd, uint8_t *buf, size_t len, off_t off)
{
    size_t done = 0;
    while (done < len) {
        ssize_t n = pread(fd, buf + done, len - done, off + (off_t)done);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return -1;
        done += (size_t)n;
    }
    return 0;
}

static int region_equals(int fd, const uint8_t *want, size_t len, off_t off)
{
    uint8_t *cur = xmalloc(len);
    int same = pread_full(fd, cur, len, off) == 0 && !memcmp(cur, want, len);
    free(cur);
    return same;
}

static int location_ok(const paths_t *p, const char *dir, char *err, size_t errlen)
{
    if (p->root[0])
        return 0;
    char real[PATH_MAX];
    if (!realpath(dir, real))
        return failf(err, errlen, "cannot resolve %s: %s", dir, strerror(errno));
    static const char *const forbidden[] = {
        "/data", "/sdcard", "/storage/emulated", "/mnt/user", "/mnt/runtime",
    };
    for (size_t i = 0; i < ARRAY_LEN(forbidden); i++) {
        size_t n = strlen(forbidden[i]);
        if (!strncmp(real, forbidden[i], n) && (real[n] == '\0' || real[n] == '/'))
            return failf(err, errlen, "%s is on userdata-backed storage; use --base on OTG, SD or /tmp",
                         real);
    }
    return 0;
}

static void rlog(const char *dir, const char *fmt, ...)
{
    char path[PATH_MAX], line[1024], now[64];
    if (!dir || !dir[0] || path_join(path, sizeof(path), dir, "revert.log") < 0)
        return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    now_utc(now, sizeof(now));
    FILE *f = fopen(path, "a");
    if (!f)
        return;
    fprintf(f, "%s %s\n", now, line);
    fflush(f);
    fsync(fileno(f));
    fclose(f);
}

static void mib_str(uint64_t lbas, uint32_t sector, char *out, size_t cap)
{
    fmt_size(lbas * sector, out, cap);
}

/* Is the unixnu partition mounted anywhere? */
static int unixnu_mounted(const paths_t *p, const state_t *s, int index)
{
    if (!s->have_mounts || index <= 0 || !s->dev.disk_node[0])
        return 0;
    char node[96];
    /* sda + 34 -> sda34; mmcblk0 + 34 -> mmcblk0p34 */
    size_t n = strlen(s->dev.disk_node);
    int needs_p = n && s->dev.disk_node[n - 1] >= '0' && s->dev.disk_node[n - 1] <= '9';
    snprintf(node, sizeof(node), "%s%s%d", s->dev.disk_node, needs_p ? "p" : "", index);
    for (size_t i = 0; i < s->mounts.n; i++) {
        char real[PATH_MAX] = "", joined[PATH_MAX];
        const char *src = s->mounts.items[i].source;
        if (src[0] != '/')
            continue;
        if (!realpath(src, real) && root_join(p, joined, sizeof(joined), src) == 0) {
            char *rp = realpath(joined, real);
            (void)rp;
        }
        if (real[0] && !strcmp(path_basename(real), node))
            return 1;
        if (strstr(src, "/by-name/unixnu"))
            return 1;
    }
    return 0;
}

int revert_run(const paths_t *p, int dry_run, int keep_gap, const char *confirm,
               char *err, size_t errlen)
{
    state_t s;
    if (state_collect(p, &s, 0, err, errlen) < 0) {
        state_free(&s);
        return -1;
    }
    if (!s.dev.disk[0] || !s.dev.sector || !s.dev.total_sectors) {
        state_free(&s);
        return failf(err, errlen, "cannot find the userdata disk: %s",
                     s.n_unsupported ? s.unsupported[0] : "unknown error");
    }
    if (s.id.boot_completed) {
        state_free(&s);
        return failf(err, errlen, "Android is running; reboot to recovery first");
    }

    int fd = open(s.dev.disk, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        state_free(&s);
        return failf(err, errlen, "cannot open %s: %s", s.dev.disk, strerror(errno));
    }
    gpt_t g;
    memset(&g, 0, sizeof(g));
    int source = GPT_SOURCE_BOTH;
    if (gpt_read_fd_lenient(fd, s.dev.sector, s.dev.total_sectors, &g, &source, err, errlen) < 0) {
        close(fd);
        state_free(&s);
        return -1;
    }
    close(fd);

    merge_t m;
    uint8_t *pa = NULL, *ba = NULL;
    size_t pal = 0, bal = 0;
    if (gpt_make_merge(&g, keep_gap, &m, &pa, &pal, &ba, &bal, err, errlen) < 0) {
        gpt_free(&g);
        state_free(&s);
        return -1;
    }
    int rc = -1;
    char save_dir[PATH_MAX] = "";
    uint32_t sec = m.sector;
    char a[32], b[32], c[32];

    printf("Disk: %s (%u-byte sectors), serial %s\n", s.dev.disk, sec,
           s.id.serial[0] ? s.id.serial : "unknown");
    if (source != GPT_SOURCE_BOTH)
        printf("WARNING: the %s GPT copy is damaged or out of date; it is rebuilt from the %s copy.\n",
               source == GPT_SOURCE_PRIMARY ? "backup" : "primary",
               source == GPT_SOURCE_PRIMARY ? "primary" : "backup");

    if (m.already) {
        if (source == GPT_SOURCE_BOTH) {
            mib_str(m.userdata_old_end - m.userdata_start + 1, sec, a, sizeof(a));
            printf("No unixnu partition: the GPT is already reverted.\n");
            printf("userdata: entry %d, LBA %" PRIu64 "..%" PRIu64 " (%s)\n",
                   m.userdata_index, m.userdata_start, m.userdata_old_end, a);
            if (m.userdata_old_end < m.last_usable)
                printf("Note: userdata ends %" PRIu64 " LBAs before the last usable LBA.\n",
                       m.last_usable - m.userdata_old_end);
            printf("STATE: reverted\n");
            rc = 0;
            goto out;
        }
        /* One copy is already merged and the other is torn: finish the job by
         * writing the rebuilt pair. */
        pal = g.primary_len;
        bal = g.backup_len;
        pa = xmalloc(pal);
        ba = xmalloc(bal);
        memcpy(pa, g.primary, pal);
        memcpy(ba, g.backup, bal);
        printf("unixnu is already gone from the surviving copy; the damaged copy will be repaired.\n");
    } else {
        mib_str(m.userdata_old_end - m.userdata_start + 1, sec, a, sizeof(a));
        mib_str(m.unixnu_end - m.unixnu_start + 1, sec, b, sizeof(b));
        mib_str(m.userdata_new_end - m.userdata_start + 1, sec, c, sizeof(c));
        printf("\nCurrent layout\n");
        printf("  userdata  entry %-3d LBA %" PRIu64 "..%" PRIu64 " (%s)\n",
               m.userdata_index, m.userdata_start, m.userdata_old_end, a);
        printf("  unixnu    entry %-3d LBA %" PRIu64 "..%" PRIu64 " (%s)\n",
               m.unixnu_index, m.unixnu_start, m.unixnu_end, b);
        if (m.unixnu_end < m.last_usable) {
            mib_str(m.last_usable - m.unixnu_end, sec, b, sizeof(b));
            printf("  free gap  LBA %" PRIu64 "..%" PRIu64 " (%s)\n",
                   m.unixnu_end + 1, m.last_usable, b);
        }
        if (m.unixnu_start > m.userdata_old_end + 1)
            printf("  free gap  LBA %" PRIu64 "..%" PRIu64 " (between userdata and unixnu)\n",
                   m.userdata_old_end + 1, m.unixnu_start - 1);
        printf("\nAfter revert\n");
        printf("  userdata  entry %-3d LBA %" PRIu64 "..%" PRIu64 " (%s)\n",
               m.userdata_index, m.userdata_start, m.userdata_new_end, c);
        printf("  unixnu    removed (entry %d cleared)\n", m.unixnu_index);
        if (m.userdata_new_end < m.last_usable)
            printf("  free gap  LBA %" PRIu64 "..%" PRIu64 " left unallocated (--keep-gap)\n",
                   m.userdata_new_end + 1, m.last_usable);
        printf("\nuserdata keeps its start, type, GUID, attributes and name; every other\n"
               "entry is unchanged. Anything stored in unixnu is lost. The Android\n"
               "filesystem is not touched now: grow it after a reboot.\n");
    }
    if (unixnu_mounted(p, &s, m.unixnu_index)) {
        failf(err, errlen, "unixnu is mounted; unmount it first");
        goto out;
    }

    char expected[256];
    snprintf(expected, sizeof(expected), "revert %s %" PRIu64 " %" PRIu64,
             s.id.serial[0] ? s.id.serial : "unknown",
             m.already ? m.userdata_start : m.unixnu_start, m.userdata_new_end);
    printf("\nCONFIRM: %s\n", expected);
    if (dry_run) {
        printf("STATE: %s\n", m.already ? "needs-repair" : "split");
        rc = 0;
        goto out;
    }
    if (!confirm || strcmp(confirm, expected)) {
        failf(err, errlen, "refusing: confirmation phrase does not match this disk");
        goto out;
    }

    /* Keep copies of what is on the disk now and what will be written. */
    {
        /* A fresh directory per run, so a second revert never overwrites the
         * images an earlier one saved. */
        char stamp[64], name[96], logical[PATH_MAX], base_os[PATH_MAX];
        now_stamp(stamp, sizeof(stamp));
        if (root_join(p, base_os, sizeof(base_os), p->base) < 0 || mkdir_p(base_os, 0755) < 0) {
            failf(err, errlen, "cannot create %s: %s", p->base, strerror(errno));
            goto out;
        }
        int made = 0;
        for (int n = 0; n < 100 && !made; n++) {
            if (n)
                snprintf(name, sizeof(name), "revert-%s-%d", stamp, n);
            else
                snprintf(name, sizeof(name), "revert-%s", stamp);
            if (path_join(logical, sizeof(logical), p->base, name) < 0 ||
                root_join(p, save_dir, sizeof(save_dir), logical) < 0) {
                failf(err, errlen, "save path is too long");
                save_dir[0] = '\0';
                goto out;
            }
            if (mkdir(save_dir, 0700) == 0)
                made = 1;
            else if (errno != EEXIST)
                break;
        }
        if (!made) {
            failf(err, errlen, "cannot create %s: %s", save_dir, strerror(errno));
            save_dir[0] = '\0';
            goto out;
        }
        if (location_ok(p, save_dir, err, errlen) < 0) {
            save_dir[0] = '\0';
            goto out;
        }
        int rfd = open(s.dev.disk, O_RDONLY | O_CLOEXEC);
        uint8_t *cp = xmalloc(pal), *cb = xmalloc(bal);
        off_t boff = (off_t)(s.dev.total_sectors * sec - bal);
        int ok = rfd >= 0 && pread_full(rfd, cp, pal, 0) == 0 && pread_full(rfd, cb, bal, boff) == 0;
        if (rfd >= 0)
            close(rfd);
        char path[PATH_MAX];
        if (ok) {
            ok = path_join(path, sizeof(path), save_dir, "gpt-primary.before") == 0 &&
                 write_file(path, cp, pal, 0600) == 0 &&
                 path_join(path, sizeof(path), save_dir, "gpt-backup.before") == 0 &&
                 write_file(path, cb, bal, 0600) == 0 &&
                 path_join(path, sizeof(path), save_dir, "gpt-primary.after") == 0 &&
                 write_file(path, pa, pal, 0600) == 0 &&
                 path_join(path, sizeof(path), save_dir, "gpt-backup.after") == 0 &&
                 write_file(path, ba, bal, 0600) == 0;
        }
        free(cp);
        free(cb);
        if (!ok) {
            failf(err, errlen, "cannot save the current GPT to %s; nothing was written", save_dir);
            goto out;
        }
        char info[PATH_MAX + 1024];
        snprintf(info, sizeof(info),
                 "disk=%s\nsector=%u\nserial=%s\nuserdata_index=%d\nuserdata_start=%" PRIu64
                 "\nuserdata_old_end=%" PRIu64 "\nuserdata_new_end=%" PRIu64
                 "\nunixnu_index=%d\nunixnu_start=%" PRIu64 "\nunixnu_end=%" PRIu64 "\n",
                 s.dev.disk, sec, s.id.serial, m.userdata_index, m.userdata_start,
                 m.userdata_old_end, m.userdata_new_end, m.unixnu_index, m.unixnu_start,
                 m.unixnu_end);
        if (path_join(path, sizeof(path), save_dir, "revert.conf") == 0)
            (void)write_text(path, info, 0600);
        rlog(save_dir, "saved current and new GPT images");
        printf("Saved the current GPT to %s\n", save_dir);
    }

    int wfd = open(s.dev.disk, O_RDWR | O_CLOEXEC);
    if (wfd < 0) {
        failf(err, errlen, "cannot open %s for writing: %s", s.dev.disk, strerror(errno));
        goto out;
    }
    off_t boff = (off_t)(s.dev.total_sectors * sec - bal);
    /* Nothing may have changed since the read above. */
    {
        gpt_t again;
        memset(&again, 0, sizeof(again));
        int src2 = 0;
        char e2[512] = "";
        if (gpt_read_fd_lenient(wfd, sec, s.dev.total_sectors, &again, &src2, e2, sizeof(e2)) < 0 ||
            src2 != source || again.primary_len != g.primary_len ||
            memcmp(again.table, g.table, (size_t)g.count * GPT_ENTRY_SIZE)) {
            gpt_free(&again);
            close(wfd);
            failf(err, errlen, "the GPT changed while revert was running; nothing was written");
            goto out;
        }
        gpt_free(&again);
    }

    if (region_equals(wfd, ba, bal, boff)) {
        printf("Backup GPT already has the reverted layout.\n");
        rlog(save_dir, "backup GPT already reverted");
    } else {
        rlog(save_dir, "backup GPT writing");
        if (pwrite_full(wfd, ba, bal, boff) < 0 || !region_equals(wfd, ba, bal, boff)) {
            rlog(save_dir, "FAILED backup GPT write: %s", strerror(errno));
            close(wfd);
            failf(err, errlen, "backup GPT write or readback failed; do not reboot. "
                  "The primary GPT is unchanged. Run revert again.");
            goto out;
        }
        rlog(save_dir, "backup GPT verified");
        printf("Backup GPT written and verified.\n");
    }
    if (region_equals(wfd, pa, pal, 0)) {
        printf("Primary GPT already has the reverted layout.\n");
        rlog(save_dir, "primary GPT already reverted");
    } else {
        rlog(save_dir, "primary GPT writing");
        if (pwrite_full(wfd, pa, pal, 0) < 0 || !region_equals(wfd, pa, pal, 0)) {
            rlog(save_dir, "FAILED primary GPT write: %s", strerror(errno));
            close(wfd);
            failf(err, errlen, "primary GPT write or readback failed; do not reboot. "
                  "The backup GPT is already reverted. Run revert again.");
            goto out;
        }
        rlog(save_dir, "primary GPT verified");
        printf("Primary GPT written and verified.\n");
    }
    {
        gpt_t fin;
        memset(&fin, 0, sizeof(fin));
        char e3[512] = "";
        if (gpt_read_fd(wfd, sec, s.dev.total_sectors, &fin, e3, sizeof(e3)) < 0 ||
            fin.primary_len != pal || memcmp(fin.primary, pa, pal) ||
            fin.backup_len != bal || memcmp(fin.backup, ba, bal) ||
            gpt_entry_by_name(&fin, "unixnu", 1)) {
            gpt_free(&fin);
            close(wfd);
            rlog(save_dir, "FAILED final GPT check: %s", e3);
            failf(err, errlen, "final GPT check failed (%s); do not reboot", e3[0] ? e3 : "mismatch");
            goto out;
        }
        gpt_free(&fin);
    }
    close(wfd);
    sync();
    rlog(save_dir, "complete");
    printf("\nREVERT COMPLETE: unixnu is removed and userdata ends at LBA %" PRIu64 ".\n"
           "The running kernel still shows the old sizes. Next:\n"
           "  1. Reboot to recovery.\n"
           "  2. Decrypt and mount /data.\n"
           "  3. Run grow to expand the Android filesystem into the reclaimed space.\n"
           "Android will also boot without grow; it just will not see the extra space.\n",
           m.userdata_new_end);
    printf("STATE: reverted\n");
    rc = 0;

out:
    if (rc < 0 && save_dir[0])
        rlog(save_dir, "STOP: %s", err);
    free(pa);
    free(ba);
    gpt_free(&g);
    state_free(&s);
    return rc;
}

static int block_size_bytes(const char *path, uint64_t *bytes)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    struct stat st;
    int rc = -1;
    if (fstat(fd, &st) == 0) {
        if (S_ISBLK(st.st_mode)) {
#ifdef BLKGETSIZE64
            if (ioctl(fd, BLKGETSIZE64, bytes) == 0)
                rc = 0;
#endif
        } else if (S_ISREG(st.st_mode)) {
            *bytes = (uint64_t)st.st_size;
            rc = 0;
        }
    }
    close(fd);
    return rc;
}

static int run_tool(const char *tool, const char *argv0, const char *arg1, const char *arg2,
                    char *err, size_t errlen)
{
    fflush(stdout);
    fflush(stderr);
    pid_t pid = fork();
    if (pid < 0)
        return failf(err, errlen, "fork failed: %s", strerror(errno));
    if (pid == 0) {
        char *const argv[] = {(char *)argv0, (char *)arg1, (char *)arg2, NULL};
        execv(tool, argv);
        fprintf(stderr, "cannot run %s: %s\n", tool, strerror(errno));
        _exit(127);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR)
            return failf(err, errlen, "waitpid failed: %s", strerror(errno));
    }
    if (!WIFEXITED(status))
        return failf(err, errlen, "%s was killed by signal %d", argv0,
                     WIFSIGNALED(status) ? WTERMSIG(status) : 0);
    if (WEXITSTATUS(status))
        return failf(err, errlen, "%s exited with status %d", argv0, WEXITSTATUS(status));
    return 0;
}

int grow_run(const paths_t *p, int dry_run, const char *resize_tool, const char *confirm,
             char *err, size_t errlen)
{
    state_t s;
    if (state_collect(p, &s, 0, err, errlen) < 0) {
        state_free(&s);
        return -1;
    }
    int rc = -1;
    if (s.id.boot_completed) {
        failf(err, errlen, "Android is running; reboot to recovery first");
        goto out;
    }
    if (!s.have_gpt) {
        failf(err, errlen, "the GPT is not consistent; run revert first (%s)",
              s.n_unsupported ? s.unsupported[0] : "unknown error");
        goto out;
    }
    if (gpt_entry_by_name(&s.gpt, "unixnu", 1)) {
        failf(err, errlen, "unixnu still exists; run revert first");
        goto out;
    }
    const gpt_entry_t *u = gpt_entry_by_index(&s.gpt, (uint32_t)s.dev.userdata_index);
    if (!u || strcmp(u->name, "userdata")) {
        failf(err, errlen, "cannot match userdata in the GPT");
        goto out;
    }
    if (u->start != s.dev.userdata_start_lba || u->end != s.dev.userdata_end_lba) {
        failf(err, errlen,
              "the kernel still shows userdata as LBA %" PRIu64 "..%" PRIu64 " but the GPT says %"
              PRIu64 "..%" PRIu64 "; reboot to recovery first",
              s.dev.userdata_start_lba, s.dev.userdata_end_lba, u->start, u->end);
        goto out;
    }
    if (!s.have_mounts || s.mounts.data_count != 1 || !s.dev.mapped[0]) {
        failf(err, errlen, "decrypt and mount /data in recovery first, so its decrypted device is known");
        goto out;
    }
    if (!s.have_fs) {
        failf(err, errlen, "cannot read the userdata F2FS superblock");
        goto out;
    }
    uint64_t dev_bytes = 0;
    if (block_size_bytes(s.dev.mapped, &dev_bytes) < 0 || !dev_bytes) {
        failf(err, errlen, "cannot read the size of %s", s.dev.mapped);
        goto out;
    }
    uint64_t section_bytes = (uint64_t)F2FS_SEGMENT_BLOCKS * F2FS_BLOCK_BYTES;
    if (dev_bytes + section_bytes < s.dev.userdata_bytes) {
        failf(err, errlen,
              "the decrypted /data device (%s, %" PRIu64 " bytes) is smaller than userdata (%"
              PRIu64 " bytes); reboot to recovery so it is set up at the new size",
              s.dev.mapped, dev_bytes, s.dev.userdata_bytes);
        goto out;
    }
    uint64_t fs_bytes = s.fs.blocks * F2FS_BLOCK_BYTES;
    char a[32], b[32], c[32];
    fmt_size(fs_bytes, a, sizeof(a));
    fmt_size(dev_bytes, b, sizeof(b));
    printf("userdata: LBA %" PRIu64 "..%" PRIu64 ", decrypted device %s\n",
           u->start, u->end, s.dev.mapped);
    printf("F2FS: %" PRIu64 " blocks (%s); device: %s\n", s.fs.blocks, a, b);
    if (fs_bytes + 2 * section_bytes >= dev_bytes) {
        printf("F2FS already fills userdata; nothing to grow.\n");
        printf("STATE: grown\n");
        rc = 0;
        goto out;
    }
    fmt_size(dev_bytes - fs_bytes, c, sizeof(c));
    printf("grow will add about %s. /data is unmounted while resize.f2fs runs.\n", c);

    char expected[256];
    snprintf(expected, sizeof(expected), "grow %s %" PRIu64 " %" PRIu64,
             s.id.serial[0] ? s.id.serial : "unknown", s.fs.blocks, dev_bytes / F2FS_BLOCK_BYTES);
    printf("\nCONFIRM: %s\n", expected);
    if (dry_run) {
        printf("STATE: needs-grow\n");
        rc = 0;
        goto out;
    }
    if (!confirm || strcmp(confirm, expected)) {
        failf(err, errlen, "refusing: confirmation phrase does not match this filesystem");
        goto out;
    }
    if (!resize_tool || access(resize_tool, X_OK) < 0) {
        failf(err, errlen, "resize.f2fs is missing or not executable (%s)",
              resize_tool ? resize_tool : "none given");
        goto out;
    }
    char mapped[PATH_MAX];
    snprintf(mapped, sizeof(mapped), "%s", s.dev.mapped);
    uint64_t before = s.fs.blocks;

    if (mounts_unmount_data(p, &s.dev, &s.mounts, err, errlen) < 0) {
        char inner[640];
        snprintf(inner, sizeof(inner), "%s", err);
        failf(err, errlen, "%s; nothing was changed", inner);
        goto out;
    }
    printf("/data unmounted. Running resize.f2fs on %s ...\n", mapped);
    if (run_tool(resize_tool, "resize.f2fs", "-F", mapped, err, errlen) < 0) {
        char inner[640];
        snprintf(inner, sizeof(inner), "%s", err);
        failf(err, errlen, "%s. Do not format /data; save the output above and run grow again "
              "after a reboot to recovery", inner);
        goto out;
    }
    f2fs_info_t after;
    char ferr[512] = "";
    if (f2fs_probe_path(mapped, dev_bytes, &after, ferr, sizeof(ferr)) < 0) {
        failf(err, errlen, "cannot read F2FS after resize: %s", ferr);
        goto out;
    }
    if (after.blocks <= before) {
        failf(err, errlen, "F2FS did not grow (%" PRIu64 " blocks before and after)", before);
        goto out;
    }
    fmt_size(after.blocks * F2FS_BLOCK_BYTES, a, sizeof(a));
    printf("\nGROW COMPLETE: F2FS is now %" PRIu64 " blocks (%s).\n"
           "/data is unmounted. Reboot to recovery or Android to use it.\n", after.blocks, a);
    printf("STATE: grown\n");
    rc = 0;
out:
    state_free(&s);
    return rc;
}
