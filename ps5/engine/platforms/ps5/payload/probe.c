/* shvi_probe.elf: read-only probe of the running game's display state.
 *
 * It reads these, with no ptrace and no writes into the game: the eboot base,
 * the display buffer globals of the video-out setup function (rva 0x851DEB0),
 * and the GOT slots of sceAgcDcbSetFlip / scePadReadState. It also dumps the
 * current display buffer(s) to /data/shvi/ for offline tiling analysis. The
 * report is /data/shvi/probe.txt. Story mode and offline only.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <ps5/kernel.h>
#include <ps5/klog.h>

#include <sys/sysctl.h>
#include <sys/user.h>

#include "notify.h"
#include "proc.h"
#include "target.h"

int sceKernelGetAppInfo(pid_t pid, void *info);

static FILE *g_out;

static void
P(const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    klog_puts(buf);
    if (g_out) {
        fputs(buf, g_out);
        fputc('\n', g_out);
        fflush(g_out);
    }
}

/* Fixed-width target reads are shared (target.h): shvi_target_rd32 / shvi_target_rd64. */

static void
hexdump(pid_t pid, const char *tag, intptr_t a, size_t n) {
    uint8_t b[256];
    if (n > sizeof(b)) n = sizeof(b);
    memset(b, 0, sizeof(b));
    int rc = shvi_copyout(pid, a, b, n);
    P("%s @%#lx rc=%d", tag, (unsigned long)a, rc);
    for (size_t i = 0; i < n; i += 16) {
        char line[128];
        int k = snprintf(line, sizeof(line), "  +%03zx:", i);
        for (size_t j = 0; j < 16 && i + j < n; j++)
            k += snprintf(line + k, sizeof(line) - k, " %02x", b[i + j]);
        P("%s", line);
    }
}

static int
dump(pid_t pid, intptr_t addr, size_t len, const char *path) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) return -1;
    size_t chunk = 1 << 20;
    uint8_t *buf = malloc(chunk);
    size_t done = 0;
    int bad = 0;
    while (done < len) {
        size_t n = len - done < chunk ? len - done : chunk;
        if (shvi_copyout(pid, addr + done, buf, n)) {
            memset(buf, 0xEE, n);
            bad++;
        }
        write(fd, buf, n);
        done += n;
    }
    free(buf);
    close(fd);
    return bad;
}

int
main(int argc, char *argv[]) {
    (void)argc;
    (void)argv;
    mkdir("/data/shvi", 0777);
    g_out = fopen("/data/shvi/probe.txt", "w");

    pid_t pid = find_game("eboot.bin");
    P("pid %d", pid);
    {
        int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
        size_t sz = 0;
        sysctl(mib, 4, NULL, &sz, NULL, 0);
        uint8_t *buf = malloc(sz);
        if (buf && !sysctl(mib, 4, buf, &sz, NULL, 0)) {
            for (uint8_t *p = buf; p < buf + sz;) {
                struct kinfo_proc *ki = (struct kinfo_proc *)p;
                if (!ki->ki_structsize) break;
                p += ki->ki_structsize;
                char title[32] = {0};
                struct { uint32_t app_id; uint64_t unk; char title_id[14]; char unk2[0x3c]; } ai;
                memset(&ai, 0, sizeof(ai));
                if (!sceKernelGetAppInfo(ki->ki_pid, &ai)) snprintf(title, sizeof(title), "%s", ai.title_id);
                P("proc %d comm '%s' td '%s' title '%s'", ki->ki_pid, ki->ki_comm, ki->ki_tdname, title);
                if (pid < 0 && !strncmp(title, "PPSA", 4)) pid = ki->ki_pid;
            }
        }
        free(buf);
        P("chosen pid %d", pid);
    }
    if (pid < 0) {
        shvi_notify("shvi probe: game not found");
        return 1;
    }
    intptr_t base = kernel_dynlib_mapbase_addr(pid, 0);
    P("base(handle0) %#lx", (unsigned long)base);
    uint32_t h = 0;
    if (!kernel_dynlib_handle(pid, "eboot.bin", &h))
        P("eboot.bin handle %u base %#lx", h, (unsigned long)kernel_dynlib_mapbase_addr(pid, h));
    const char *mods[] = {"libSceAgc.sprx", "libSceAgcDriver.sprx", "libSceVideoOut.sprx",
                          "libScePad.sprx", "libkernel.sprx", "libc.sprx", "libSceLibcInternal.sprx"};
    for (size_t i = 0; i < sizeof(mods) / sizeof(mods[0]); i++) {
        uint32_t mh = 0;
        int rc = kernel_dynlib_handle(pid, mods[i], &mh);
        P("mod %s rc=%d handle=%u base=%#lx", mods[i], rc, mh,
          rc ? 0ul : (unsigned long)kernel_dynlib_mapbase_addr(pid, mh));
    }

    hexdump(pid, "elf head", base, 64);

    P("GOT SetFlip      %#lx", (unsigned long)shvi_target_rd64(pid, base + 0xa3eb6c0));
    P("GOT PadReadState %#lx", (unsigned long)shvi_target_rd64(pid, base + 0xa3ea780));
    P("GOT SubmitFlip   %#lx", (unsigned long)shvi_target_rd64(pid, base + 0xa3eaa70));
    P("GOT SubmitDcb    %#lx", (unsigned long)shvi_target_rd64(pid, base + 0xa3eb480));
    P("prot GOT page %d", kernel_get_vmem_protection(pid, base + 0xa3eb000, 0x1000));

    uint32_t count = shvi_target_rd32(pid, base + 0xE7BBAC4);
    uint64_t wh = shvi_target_rd64(pid, base + 0xE7BBA84);
    uint8_t fmt = (uint8_t)shvi_target_rd32(pid, base + 0xE7BBA94);
    uint8_t plane2 = (uint8_t)shvi_target_rd32(pid, base + 0xE7BBAAC);
    uint64_t wh2 = shvi_target_rd64(pid, base + 0xE7BBAA4);
    uint8_t fmt2 = (uint8_t)shvi_target_rd32(pid, base + 0xE7BBB40);
    uint32_t cur = shvi_target_rd32(pid, base + 0xE7BB968);
    uint32_t vo_main = shvi_target_rd32(pid, base + 0xE3BD530), vo_2 = shvi_target_rd32(pid, base + 0xE3BECF4);
    P("count %u wh %ux%u fmt %u | plane2 %u wh2 %ux%u fmt2 %u | cur %u | vo %u %u", count,
      (unsigned)wh, (unsigned)(wh >> 32), fmt, plane2, (unsigned)wh2, (unsigned)(wh2 >> 32), fmt2,
      cur, vo_main, vo_2);
    hexdump(pid, "buffers 0xE3BEE20", base + 0xE3BEE20, 32 * 6);
    hexdump(pid, "sizes 0xE3BEEE0", base + 0xE3BEEE0, 32);
    hexdump(pid, "globals 0xE7BBA80", base + 0xE7BBA80, 0xF0);

    intptr_t rts = (intptr_t)shvi_target_rd64(pid, base + 0xE7BBB58);
    intptr_t rts2 = (intptr_t)shvi_target_rd64(pid, base + 0xE7BBB68);
    P("rt arrays %#lx %#lx", (unsigned long)rts, (unsigned long)rts2);
    for (uint32_t i = 0; i < count && i < 4; i++) {
        intptr_t rt = (intptr_t)shvi_target_rd64(pid, rts + 8 * i);
        intptr_t tex = (intptr_t)shvi_target_rd64(pid, rt + 8);
        char tag[64];
        snprintf(tag, sizeof(tag), "rt[%u] %#lx", i, (unsigned long)rt);
        hexdump(pid, tag, rt, 64);
        snprintf(tag, sizeof(tag), "tex[%u] %#lx", i, (unsigned long)tex);
        hexdump(pid, tag, tex, 160);
    }

    /* Dump the buffer the game shows now (cur) and the one before it. */
    uint32_t w = (uint32_t)wh, hh = (uint32_t)(wh >> 32);
    if (count && count <= 8 && w && w <= 7680 && hh && hh <= 4320) {
        /* Whole 128x128 tiles (GFX10 SW_64K_R_X, 64 KiB each): 2160 rows end inside the 17th tile row. */
        size_t len = (size_t)((w + 127) / 128) * ((hh + 127) / 128) * 0x10000;
        for (uint32_t k = 0; k < 2; k++) {
            uint32_t idx = (cur + count - k) % count;
            intptr_t a = (intptr_t)shvi_target_rd64(pid, base + 0xE3BEE20 + 32 * idx);
            P("buffer[%u] addr %#lx prot %d", idx, (unsigned long)a,
              kernel_get_vmem_protection(pid, a, 0x1000));
            char path[64];
            snprintf(path, sizeof(path), "/data/shvi/fb%u.bin", idx);
            P("dump %s len %zu bad_chunks %d", path, len, dump(pid, a, len, path));
        }
        if (plane2 == 1) {
            uint32_t w2 = (uint32_t)wh2, h2 = (uint32_t)(wh2 >> 32);
            intptr_t a = (intptr_t)shvi_target_rd64(pid, base + 0xE3BEE20 + 32 * (count + cur));
            size_t l2 = ((size_t)w2 * h2 * 4 + 0xFFFF) & ~(size_t)0xFFFF;
            P("plane2 buffer addr %#lx", (unsigned long)a);
            P("dump plane2 len %zu bad %d", l2, dump(pid, a, l2, "/data/shvi/fb_plane2.bin"));
        }
    }
    P("DONE");
    if (g_out) fclose(g_out);
    shvi_notify("shvi probe: done, see /data/shvi/probe.txt");
    return 0;
}
