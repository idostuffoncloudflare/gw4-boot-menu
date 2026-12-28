/*
 * The only init between the kernel and AsteroidOS: maps the partitions listed in
 * /.asteroid/map with the device mapper, mounts them, passes on the Wi-Fi module
 * and starts /system/bin/init (fresh-stage1) of the root, which starts systemd.
 * On failure the watch restarts.
 *
 * map: one extent a line, in 512-byte sectors, extents of a device in order:
 *   name partition target-start length partition-start
 * "root" is mounted read-write on /, any other name read-only on /name.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/dm-ioctl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#define MAP "/.asteroid/map"
#define MODULE "/overlay.d/sbin/kmod-ifxdhd.ko"
#define ROOT "/newroot"
#define MAX 32

struct extent { char name[16], part[32]; unsigned long long at, len, from; };
static struct extent ext[MAX];
static int kmsg = -1;

static void say(const char *fmt, ...)
{
    char line[256];
    int n = snprintf(line, sizeof(line), "<5>tiny-init: ");
    va_list ap;
    va_start(ap, fmt);
    n += vsnprintf(line + n, sizeof(line) - n, fmt, ap);
    va_end(ap);
    if (n >= (int)sizeof(line))
        n = sizeof(line) - 1;
    (void)!write(kmsg >= 0 ? kmsg : 2, line, n);
}

/* The extents of one device must follow each other without a gap. */
static int read_map(const char *file)
{
    char line[160], extra;
    int n = 0;
    FILE *f = fopen(file, "re");
    if (!f)
        return -1;
    while (fgets(line, sizeof(line), f)) {
        struct extent *e = &ext[n];
        unsigned long long want = 0;
        if (*line == '#' || *line == '\n')
            continue;
        if (n == MAX || sscanf(line, "%15s %31s %llu %llu %llu %c", e->name, e->part, &e->at, &e->len, &e->from,
                               &extra) != 5 || !e->len || strchr(e->name, '/'))
            goto bad;
        for (int i = 0; i < n; i++)
            if (!strcmp(ext[i].name, e->name))
                want = ext[i].at + ext[i].len;
        if (e->at != want || (want && strcmp(ext[n - 1].name, e->name)))
            goto bad;
        n++;
    }
    fclose(f);
    return n && !strcmp(ext[0].name, "root") ? n : -1;
bad:
    fclose(f);
    return -1;
}

#ifndef TEST
static void fail(const char *what)
{
    say("FAILED %s: %s\n", what, strerror(errno));
    sync();
    sleep(3);
    reboot(RB_AUTOBOOT);
    for (;;)
        pause();
}

/* major:minor of the partition with this name; the storage may take a moment */
static int find_part(const char *name, char *dev, size_t size)
{
    char path[300], buf[512], want[48];
    snprintf(want, sizeof(want), "PARTNAME=%s\n", name);
    for (int t = 0; t < 100; t++) {
        DIR *d = opendir("/sys/class/block");
        struct dirent *e;
        while (d && (e = readdir(d))) {
            int fd, n, ma, mi;
            snprintf(path, sizeof(path), "/sys/class/block/%s/uevent", e->d_name);
            if ((fd = open(path, O_RDONLY | O_CLOEXEC)) < 0)
                continue;
            n = read(fd, buf, sizeof(buf) - 1);
            close(fd);
            buf[n > 0 ? n : 0] = 0;
            if (strstr(buf, want) && sscanf(buf, "MAJOR=%d\nMINOR=%d", &ma, &mi) == 2) {
                snprintf(dev, size, "%d:%d", ma, mi);
                closedir(d);
                return 0;
            }
        }
        if (d)
            closedir(d);
        usleep(100000);
    }
    errno = ENODEV;
    return -1;
}

static struct dm_ioctl *request(char *buf, size_t size, const char *name)
{
    struct dm_ioctl *io = (void *)buf;
    memset(buf, 0, size);
    io->version[0] = 4;
    io->data_size = size;
    io->data_start = sizeof(*io);
    strcpy(io->name, name);
    return io;
}

/* Maps the device whose first extent is ext[i] as node; returns the next i. */
static int map(int dm, int i, int n, const char *node)
{
    static char buf[16384] __attribute__((aligned(8)));
    const int first = i;
    char dev[32], *p;
    struct dm_ioctl *io = request(buf, sizeof(buf), ext[i].name);
    dev_t id;
    if (ioctl(dm, DM_DEV_CREATE, io))
        return -1;
    id = io->dev;
    io = request(buf, sizeof(buf), ext[i].name);
    if (strcmp(ext[i].name, "root"))
        io->flags = DM_READONLY_FLAG;
    for (p = buf + sizeof(*io); i < n && !strcmp(ext[i].name, ext[first].name); i++) {
        struct dm_target_spec *t = (void *)p;
        if (find_part(ext[i].part, dev, sizeof(dev)))
            return -1;
        t->sector_start = ext[i].at;
        t->length = ext[i].len;
        strcpy(t->target_type, "linear");
        int len = sprintf(p + sizeof(*t), "%s %llu", dev, ext[i].from) + 1;
        t->next = (sizeof(*t) + len + 7) & ~7;
        p += t->next;
        io->target_count++;
    }
    if (ioctl(dm, DM_TABLE_LOAD, io))
        return -1;
    io = request(buf, sizeof(buf), ext[first].name); /* no suspend flag: resume */
    if (ioctl(dm, DM_DEV_SUSPEND, io))
        return -1;
    unlink(node);
    if (mknod(node, S_IFBLK | 0600, id))
        return -1;
    return i;
}

static int copy(const char *from, const char *to)
{
    static char buf[65536];
    ssize_t n;
    int in = open(from, O_RDONLY | O_CLOEXEC), r = 0;
    int out = open(to, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (in < 0 || out < 0)
        return -1;
    while ((n = read(in, buf, sizeof(buf))) > 0)
        if (write(out, buf, n) != n)
            r = -1;
    close(in);
    return close(out) || n < 0 ? -1 : r;
}

/* Frees the ramdisk: only what is on its own file system. */
static void empty(int dir, dev_t dev)
{
    DIR *d = fdopendir(dir);
    struct dirent *e;
    struct stat st;
    while (d && (e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..") ||
            fstatat(dirfd(d), e->d_name, &st, AT_SYMLINK_NOFOLLOW) || st.st_dev != dev)
            continue;
        if (S_ISDIR(st.st_mode)) {
            int sub = openat(dirfd(d), e->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (sub >= 0)
                empty(sub, dev);
            unlinkat(dirfd(d), e->d_name, AT_REMOVEDIR);
        } else {
            unlinkat(dirfd(d), e->d_name, 0);
        }
    }
    if (d)
        closedir(d);
}

int main(void)
{
    static const char *const api[] = {"/dev", "/proc", "/sys"};
    char node[64], dir[64];
    struct stat st, rst;
    int dm, n, old;

    if (getpid() != 1)
        return 1;
    for (int i = 0; i < 3; i++)
        mkdir(api[i], 0755);
    if (mount("devtmpfs", "/dev", "devtmpfs", MS_NOSUID, "mode=0755"))
        fail("devtmpfs");
    kmsg = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    say("start\n");
    if (mount("proc", "/proc", "proc", 0, NULL) || mount("sysfs", "/sys", "sysfs", 0, NULL))
        fail("proc and sys");
    if ((n = read_map(MAP)) < 0)
        fail("map");
    if ((dm = open("/dev/mapper/control", O_RDWR | O_CLOEXEC)) < 0)
        fail("device mapper");
    mkdir(ROOT, 0755);
    for (int i = 0; i < n;) {
        const char *name = ext[i].name;
        int root = !strcmp(name, "root");
        snprintf(node, sizeof(node), "/.asteroid/%s", name);
        snprintf(dir, sizeof(dir), root ? ROOT : ROOT "/%s", name);
        if ((i = map(dm, i, n, node)) < 0)
            fail(name);
        if (mount(node, dir, "ext4", root ? MS_NOATIME : MS_RDONLY | MS_NOATIME, root ? NULL : "noload"))
            fail(dir);
        say("%s mounted\n", name);
    }
    close(dm);

    /* where fresh-stage1 looks for it; it detaches /data itself */
    if (mount("tmpfs", ROOT "/data", "tmpfs", MS_NOSUID | MS_NODEV, "mode=0700") ||
        mkdir(ROOT "/data/overlay.d", 0700) || mkdir(ROOT "/data/overlay.d/sbin", 0700) ||
        copy(MODULE, ROOT "/data" MODULE))
        say("no Wi-Fi module: %s\n", strerror(errno));

    if (stat(ROOT "/system/bin/init", &st) || !S_ISREG(st.st_mode))
        fail("no init in the root");
    for (int i = 0; i < 3; i++) {
        snprintf(dir, sizeof(dir), ROOT "%s", api[i]);
        if (mount(api[i], dir, NULL, MS_MOVE, NULL))
            fail(dir);
    }
    old = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (chdir(ROOT) || old < 0 || fstat(old, &rst))
        fail("chdir");
    empty(old, rst.st_dev);
    if (mount(".", "/", NULL, MS_MOVE, NULL) || chroot(".") || chdir("/"))
        fail("new root");
    say("handing over to AsteroidOS\n");
    execl("/system/bin/init", "/system/bin/init", (char *)NULL);
    fail("exec");
}
#else
int main(int c, char **v)
{
    int n = c > 1 ? read_map(v[1]) : -1;
    for (int i = 0; i < n; i++)
        printf("%s %s %llu %llu %llu\n", ext[i].name, ext[i].part, ext[i].at, ext[i].len, ext[i].from);
    return n < 0;
}
#endif
