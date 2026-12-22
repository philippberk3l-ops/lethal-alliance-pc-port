/* io.c - the UMD (read straight from the ISO), the memory stick (a folder
   next to the program) and the PSP's file system calls. */
#include "kernel.h"
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>

#define A(n) (c->r[4 + (n)])

/* ------------------------------------------------------------------ the ISO */

typedef struct { char *path; u32 lba, size; int dir; } IsoEntry;
static HANDLE g_iso = INVALID_HANDLE_VALUE;
static IsoEntry *g_ents;
static int g_nents, g_cap;
static u32 g_iso_sectors;

static void iso_read(u64 off, void *buf, u32 n)
{
    OVERLAPPED ov = {0};
    ov.Offset = (DWORD)off;
    ov.OffsetHigh = (DWORD)(off >> 32);
    DWORD got = 0;
    if (!ReadFile(g_iso, buf, n, &got, &ov) || got < n)
        memset((u8 *)buf + got, 0, n - got);
}

static void add_entry(const char *path, u32 lba, u32 size, int dir)
{
    if (g_nents == g_cap) { g_cap = g_cap ? g_cap * 2 : 1024; g_ents = realloc(g_ents, g_cap * sizeof *g_ents); }
    g_ents[g_nents].path = _strdup(path);
    for (char *p = g_ents[g_nents].path; *p; p++) *p = (char)toupper(*p);
    g_ents[g_nents].lba = lba; g_ents[g_nents].size = size; g_ents[g_nents].dir = dir;
    g_nents++;
}

static void walk(u32 lba, u32 size, const char *path, int depth)
{
    if (depth > 16) return;
    u8 *data = malloc(size + 2048);
    iso_read((u64)lba * 2048, data, size);
    u32 off = 0;
    while (off < size) {
        u8 ln = data[off];
        if (!ln) { off = (off / 2048 + 1) * 2048; continue; }
        u8 *rec = data + off;
        off += ln;
        u32 elba = *(u32 *)(rec + 2), esz = *(u32 *)(rec + 10);
        int nl = rec[32];
        if (nl == 1 && (rec[33] == 0 || rec[33] == 1)) continue;
        char name[256], full[512];
        memcpy(name, rec + 33, nl); name[nl] = 0;
        char *semi = strchr(name, ';'); if (semi) *semi = 0;
        snprintf(full, sizeof full, "%s/%s", path, name);
        add_entry(full, elba, esz, rec[25] & 2);
        if (rec[25] & 2) walk(elba, esz, full, depth + 1);
    }
    free(data);
}

static int find_iso_file(char *out, const char *dir)
{
    char pat[MAX_PATH];
    WIN32_FIND_DATAA fd;
    snprintf(pat, sizeof pat, "%s\\*.iso", dir);
    HANDLE h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    snprintf(out, MAX_PATH, "%s\\%s", dir, fd.cFileName);
    FindClose(h);
    return 1;
}

int iso_open(const char *path)
{
    char p[MAX_PATH];
    if (path) snprintf(p, sizeof p, "%s", path);
    else if (!find_iso_file(p, g_exe_dir)) {
        char parent[MAX_PATH];
        snprintf(parent, sizeof parent, "%s\\..", g_exe_dir);
        if (!find_iso_file(p, parent)) return 0;
    }
    g_iso = CreateFileA(p, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (g_iso == INVALID_HANDLE_VALUE) return 0;
    LARGE_INTEGER sz;
    GetFileSizeEx(g_iso, &sz);
    g_iso_sectors = (u32)(sz.QuadPart / 2048);
    u8 pvd[2048];
    iso_read(16 * 2048, pvd, 2048);
    if (memcmp(pvd + 1, "CD001", 5)) return 0;
    walk(*(u32 *)(pvd + 156 + 2), *(u32 *)(pvd + 156 + 10), "", 0);
    rt_log("ISO %s: %d files and folders", p, g_nents);
    return 1;
}

static IsoEntry *iso_find(const char *path)
{
    char up[512];
    int n = 0;
    for (const char *s = path; *s && n < 510; s++) up[n++] = (char)toupper(*s);
    up[n] = 0;
    while (n > 1 && up[n - 1] == '/') up[--n] = 0;
    for (int i = 0; i < g_nents; i++)
        if (!strcmp(g_ents[i].path, up)) return &g_ents[i];
    return NULL;
}

u8 *iso_read_whole(const char *path, u32 *size)
{
    IsoEntry *e = iso_find(path);
    if (!e || e->dir) return NULL;
    u8 *buf = malloc(e->size ? e->size : 1);
    iso_read((u64)e->lba * 2048, buf, e->size);
    *size = e->size;
    return buf;
}

/* ------------------------------------------------------------------ paths */

static char g_cwd[256] = "disc0:/PSP_GAME/USRDIR";

enum { DEV_NONE, DEV_UMD, DEV_MS, DEV_HOST };

/* Turns a PSP path into a device and a clean path on it ("/PSP_GAME/..."). */
static int resolve(const char *in, char *out, size_t outsz)
{
    char full[512];
    if (!strchr(in, ':')) {
        if (in[0] == '/') {
            const char *colon = strchr(g_cwd, ':');
            snprintf(full, sizeof full, "%.*s%s", (int)(colon - g_cwd + 1), g_cwd, in);
        } else snprintf(full, sizeof full, "%s/%s", g_cwd, in);
    } else snprintf(full, sizeof full, "%s", in);
    char *colon = strchr(full, ':');
    char dev[32];
    int dn = (int)(colon - full);
    if (dn >= (int)sizeof dev) dn = sizeof dev - 1;
    for (int i = 0; i < dn; i++) dev[i] = (char)tolower(full[i]);
    dev[dn] = 0;
    int kind = DEV_NONE;
    if (!strcmp(dev, "disc0") || !strcmp(dev, "umd0") || !strcmp(dev, "umd1") || !strcmp(dev, "umd")) kind = DEV_UMD;
    else if (!strcmp(dev, "ms0") || !strcmp(dev, "fatms0")) kind = DEV_MS;
    else if (!strncmp(dev, "host", 4)) kind = DEV_HOST;
    /* normalise: backslashes, "//", ".", ".." */
    const char *p = colon + 1;
    char parts[32][128];
    int np = 0;
    while (*p) {
        while (*p == '/' || *p == '\\') p++;
        if (!*p) break;
        int k = 0;
        char seg[128];
        while (*p && *p != '/' && *p != '\\' && k < 127) seg[k++] = *p++;
        seg[k] = 0;
        if (!strcmp(seg, ".")) continue;
        if (!strcmp(seg, "..")) { if (np) np--; continue; }
        if (np < 32) strcpy(parts[np++], seg);
    }
    size_t o = 0;
    out[0] = 0;
    for (int i = 0; i < np && o + 2 < outsz; i++) o += snprintf(out + o, outsz - o, "/%s", parts[i]);
    if (!np) snprintf(out, outsz, "/");
    return kind;
}

static void ms_host_path(char *out, size_t n, const char *path)
{
    snprintf(out, n, "%s\\LethalAlliancePC_saves%s", g_exe_dir, path);
    for (char *q = out; *q; q++) if (*q == '/') *q = '\\';
}

static void make_dirs_for(const char *hostpath)
{
    char tmp[MAX_PATH];
    snprintf(tmp, sizeof tmp, "%s", hostpath);
    for (char *q = tmp + 3; *q; q++)
        if (*q == '\\') { *q = 0; CreateDirectoryA(tmp, NULL); *q = '\\'; }
}

/* ------------------------------------------------------------------ open files */

typedef struct {
    int used, kind;
    u32 lba;           /* UMD: first sector of the file */
    u64 size, pos;
    HANDLE h;          /* memory stick */
    s64 async_result;
    int async_pending, close_after_async;
    char path[256];
} PspFile;

#define MAX_FDS 64
static PspFile g_fds[MAX_FDS];

static int fd_new(void)
{
    for (int i = 3; i < MAX_FDS; i++)
        if (!g_fds[i].used) { memset(&g_fds[i], 0, sizeof g_fds[i]); g_fds[i].used = 1; return i; }
    return -1;
}

static PspFile *fd_get(u32 fd) { return fd < MAX_FDS && g_fds[fd].used ? &g_fds[fd] : NULL; }

static s64 do_open(const char *ppath, u32 flags)
{
    char path[512];
    int kind = resolve(ppath, path, sizeof path);
    int fd = fd_new();
    if (fd < 0) return (s32)0x80010018;     /* too many open files */
    PspFile *f = &g_fds[fd];
    f->kind = kind;
    snprintf(f->path, sizeof f->path, "%s", ppath);
    if (kind == DEV_UMD) {
        unsigned lbn, size;
        if (sscanf(path, "/sce_lbn0x%x_size0x%x", &lbn, &size) == 2 || sscanf(path, "/sce_lbn%u_size%u", &lbn, &size) == 2) {
            f->lba = lbn; f->size = size;
        } else {
            IsoEntry *e = iso_find(path);
            if (!e || e->dir) { f->used = 0; return (s32)ERR_NOT_FOUND_FILE; }
            f->lba = e->lba; f->size = e->size;
        }
        if (g_set.log_hle) rt_log("open %s -> fd %d (%llu bytes)", ppath, fd, (unsigned long long)f->size);
        return fd;
    }
    if (kind == DEV_MS) {
        char hp[MAX_PATH];
        ms_host_path(hp, sizeof hp, path);
        DWORD access = 0, disp = OPEN_EXISTING;
        if ((flags & 3) != 2) access |= GENERIC_READ;
        if (flags & 2) access |= GENERIC_WRITE;
        if (flags & 0x200) { disp = (flags & 0x400) ? CREATE_ALWAYS : OPEN_ALWAYS; make_dirs_for(hp); }
        else if (flags & 0x400) disp = TRUNCATE_EXISTING;
        f->h = CreateFileA(hp, access, FILE_SHARE_READ, NULL, disp, FILE_ATTRIBUTE_NORMAL, NULL);
        if (f->h == INVALID_HANDLE_VALUE) { f->used = 0; return (s32)ERR_NOT_FOUND_FILE; }
        LARGE_INTEGER sz; GetFileSizeEx(f->h, &sz);
        f->size = sz.QuadPart;
        if (flags & 0x100) f->pos = f->size;
        if (g_set.log_hle) rt_log("open %s -> fd %d (memory stick)", ppath, fd);
        return fd;
    }
    f->used = 0;
    return (s32)ERR_NOT_FOUND_FILE;
}

static s64 do_read(u32 fd, u32 buf, u32 n)
{
    PspFile *f = fd_get(fd);
    if (!f) return (s32)ERR_BAD_FILE;
    if (f->kind == DEV_UMD) {
        if (f->pos >= f->size) return 0;
        if (f->pos + n > f->size) n = (u32)(f->size - f->pos);
        iso_read((u64)f->lba * 2048 + f->pos, PTR(buf), n);
        f->pos += n;
        return n;
    }
    DWORD got = 0;
    LARGE_INTEGER li; li.QuadPart = f->pos;
    SetFilePointerEx(f->h, li, NULL, FILE_BEGIN);
    ReadFile(f->h, PTR(buf), n, &got, NULL);
    f->pos += got;
    return got;
}

static s64 do_seek(u32 fd, s64 off, u32 whence)
{
    PspFile *f = fd_get(fd);
    if (!f) return (s32)ERR_BAD_FILE;
    s64 base = whence == 1 ? (s64)f->pos : whence == 2 ? (s64)f->size : 0;
    if (base + off < 0) return (s32)ERR_INVALID_ARGUMENT;
    f->pos = base + off;
    return f->pos;
}

static void do_close(u32 fd)
{
    PspFile *f = fd_get(fd);
    if (!f) return;
    if (f->h && f->h != INVALID_HANDLE_VALUE) CloseHandle(f->h);
    f->used = 0;
}

/* ------------------------------------------------------------------ system calls */

u32 io_Open(CPU *c)
{
    s64 r = do_open((const char *)PTR(A(0)), A(1));
    if (r < 0 && g_set.log_hle) rt_log("open \"%s\" (flags %X) failed: %08X", (const char *)PTR(A(0)), A(1), (u32)r);
    return (u32)r;
}
u32 io_Close(CPU *c) { if (!fd_get(A(0))) return ERR_BAD_FILE; do_close(A(0)); return 0; }
u32 io_Read(CPU *c)
{
    u32 r = (u32)do_read(A(0), A(1), A(2));
    PspFile *f = fd_get(A(0));
    if (f && f->kind == DEV_UMD) thread_let_others(500);
    return r;
}

u32 io_Write(CPU *c)
{
    if (A(0) == 1 || A(0) == 2) {
        char buf[1024];
        u32 n = A(2) < sizeof buf - 1 ? A(2) : sizeof buf - 1;
        memcpy(buf, PTR(A(1)), n); buf[n] = 0;
        while (n && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) buf[--n] = 0;
        rt_log("game: %s", buf);
        return A(2);
    }
    PspFile *f = fd_get(A(0));
    if (!f) return ERR_BAD_FILE;
    if (f->kind != DEV_MS) return 0x8001000Du;   /* read-only device */
    DWORD put = 0;
    LARGE_INTEGER li; li.QuadPart = f->pos;
    SetFilePointerEx(f->h, li, NULL, FILE_BEGIN);
    WriteFile(f->h, PTR(A(1)), A(2), &put, NULL);
    f->pos += put;
    if (f->pos > f->size) f->size = f->pos;
    return put;
}

/* 64-bit arguments go in an even/odd register pair: offset is in a2:a3, whence in t0. */
u32 io_Lseek(CPU *c)
{
    s64 r = do_seek(A(0), (s64)((u64)A(2) | ((u64)A(3) << 32)), A(4));
    c->r[3] = (u32)((u64)r >> 32);
    return (u32)r;
}

u32 io_OpenAsync(CPU *c)
{
    s64 r = do_open((const char *)PTR(A(0)), A(1));
    if (r < 0) return (u32)r;
    g_fds[r].async_result = r;
    g_fds[r].async_pending = 1;
    return (u32)r;
}

u32 io_ReadAsync(CPU *c)
{
    PspFile *f = fd_get(A(0));
    if (!f) return ERR_BAD_FILE;
    f->async_result = do_read(A(0), A(1), A(2));
    f->async_pending = 1;
    return 0;
}

u32 io_LseekAsync(CPU *c)
{
    PspFile *f = fd_get(A(0));
    if (!f) return ERR_BAD_FILE;
    f->async_result = do_seek(A(0), (s64)((u64)A(2) | ((u64)A(3) << 32)), A(4));
    f->async_pending = 1;
    return 0;
}

u32 io_CloseAsync(CPU *c)
{
    PspFile *f = fd_get(A(0));
    if (!f) return ERR_BAD_FILE;
    f->async_result = 0;
    f->async_pending = 1;
    f->close_after_async = 1;
    return 0;
}

static u32 async_done(CPU *c)
{
    PspFile *f = fd_get(A(0));
    if (!f) return ERR_BAD_FILE;
    if (!f->async_pending) return 0x80010016u;
    SW(A(1), (u32)f->async_result);
    SW(A(1) + 4, (u32)((u64)f->async_result >> 32));
    f->async_pending = 0;
    if (f->close_after_async) do_close(A(0));
    return 0;
}

u32 io_WaitAsync(CPU *c) { return async_done(c); }
u32 io_PollAsync(CPU *c) { return async_done(c); }
u32 io_ChangeAsyncPriority(CPU *c) { return 0; }

u32 io_Chdir(CPU *c)
{
    const char *p = (const char *)PTR(A(0));
    if (strchr(p, ':')) snprintf(g_cwd, sizeof g_cwd, "%s", p);
    else { char t[256]; snprintf(t, sizeof t, "%s/%s", g_cwd, p); snprintf(g_cwd, sizeof g_cwd, "%s", t); }
    size_t n = strlen(g_cwd);
    while (n > 1 && g_cwd[n - 1] == '/') g_cwd[--n] = 0;
    rt_log("current folder is now %s", g_cwd);
    return 0;
}

u32 io_Rename(CPU *c)
{
    char a[512], b[512], ha[MAX_PATH], hb[MAX_PATH];
    if (resolve((const char *)PTR(A(0)), a, sizeof a) != DEV_MS) return ERR_NOT_FOUND_FILE;
    resolve((const char *)PTR(A(1)), b, sizeof b);
    ms_host_path(ha, sizeof ha, a);
    ms_host_path(hb, sizeof hb, b);
    return MoveFileExA(ha, hb, MOVEFILE_REPLACE_EXISTING) ? 0 : ERR_NOT_FOUND_FILE;
}

u32 io_Ioctl(CPU *c)
{
    PspFile *f = fd_get(A(0));
    if (!f) return ERR_BAD_FILE;
    u32 cmd = A(1), out = A(4), outlen = A(5);
    switch (cmd) {
    case 0x01020006: if (out && outlen >= 4) SW(out, f->lba); return 0;            /* file's first sector */
    case 0x01020007: if (out && outlen >= 8) { SW(out, (u32)f->size); SW(out + 4, 0); } return 0;
    case 0x01010005: if (A(2)) f->pos = LW(A(2)) * (u64)2048; return 0;           /* seek in sectors */
    case 0x01020004: if (out && outlen >= 4) SW(out, (u32)f->pos); return 0;    /* current position in the file */
    case 0x01F010DB: case 0x01F30003: case 0x01010009: return 0;                  /* read-ahead / cache hints */
    }
    rt_log("sceIoIoctl %X on %s (fd %d) not handled", cmd, f->path, A(0));
    return 0;
}

u32 io_Devctl(CPU *c)
{
    const char *dev = (const char *)PTR(A(0));
    u32 cmd = A(1), in = A(2), out = A(4), outlen = A(5);
    switch (cmd) {
    case 0x02025806: if (out) SW(out, 1); return 0;          /* memory stick inserted */
    case 0x02415821: case 0x02415822: return 0;              /* (un)register memory stick callback */
    case 0x02025801: if (out) SW(out, 4); return 0;          /* memory stick state: ready */
    case 0x02425818:                                         /* free space: write through a pointer */
        if (in) {
            u32 p = LW(in);
            SW(p + 0, 0x8000); SW(p + 4, 0x6000); SW(p + 8, 1024); SW(p + 12, 1024); SW(p + 16, 0x10000);
        }
        return 0;
    case 0x02425823: if (out && outlen >= 4) SW(out, 1); return 0;
    }
    rt_log("sceIoDevctl %s %X not handled", dev, cmd);
    return 0;
}

/* Folder listings: UMD folders from the ISO, memory stick folders from disk. */
typedef struct { int used, kind, idx; char path[512]; HANDLE fh; WIN32_FIND_DATAA fd; int first; } OpenDir;
static OpenDir g_dirs[16];

u32 io_Dopen(CPU *c)
{
    for (int i = 0; i < 16; i++) {
        if (g_dirs[i].used) continue;
        OpenDir *d = &g_dirs[i];
        memset(d, 0, sizeof *d);
        d->kind = resolve((const char *)PTR(A(0)), d->path, sizeof d->path);
        if (d->kind == DEV_UMD) {
            IsoEntry *e = iso_find(d->path);
            if (!e || !e->dir) { if (strcmp(d->path, "/")) return ERR_NOT_FOUND_FILE; }
        } else if (d->kind == DEV_MS) {
            char hp[MAX_PATH], pat[MAX_PATH];
            ms_host_path(hp, sizeof hp, d->path);
            snprintf(pat, sizeof pat, "%s\\*", hp);
            d->fh = FindFirstFileA(pat, &d->fd);
            if (d->fh == INVALID_HANDLE_VALUE) return ERR_NOT_FOUND_FILE;
            d->first = 1;
        } else return ERR_NOT_FOUND_FILE;
        d->used = 1;
        return 0x100 + i;
    }
    return 0x80010018u;
}

static void put_dirent(u32 p, const char *name, u32 size, int dir)
{
    memset(PTR(p), 0, 0x58 + 256);
    SW(p + 0, dir ? 0x11FF : 0x21FF);         /* mode */
    SW(p + 4, dir ? 0x10 : 0x20);             /* attributes */
    SW(p + 8, size);
    strncpy((char *)PTR(p + 0x58), name, 255);
}

u32 io_Dread(CPU *c)
{
    u32 i = A(0) - 0x100;
    if (i >= 16 || !g_dirs[i].used) return ERR_BAD_FILE;
    OpenDir *d = &g_dirs[i];
    if (d->kind == DEV_UMD) {
        char up[512];
        snprintf(up, sizeof up, "%s", strcmp(d->path, "/") ? d->path : "");
        for (char *q = up; *q; q++) *q = (char)toupper(*q);
        size_t n = strlen(up);
        for (; d->idx < g_nents; d->idx++) {
            IsoEntry *e = &g_ents[d->idx];
            if (strncmp(e->path, up, n) || e->path[n] != '/' || strchr(e->path + n + 1, '/')) continue;
            put_dirent(A(1), e->path + n + 1, e->size, e->dir);
            d->idx++;
            return 1;
        }
        return 0;
    }
    for (;;) {
        if (!d->first && !FindNextFileA(d->fh, &d->fd)) return 0;
        d->first = 0;
        if (!strcmp(d->fd.cFileName, ".") || !strcmp(d->fd.cFileName, "..")) continue;
        put_dirent(A(1), d->fd.cFileName, d->fd.nFileSizeLow, d->fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY);
        return 1;
    }
}

u32 io_Dclose(CPU *c)
{
    u32 i = A(0) - 0x100;
    if (i >= 16 || !g_dirs[i].used) return ERR_BAD_FILE;
    if (g_dirs[i].fh && g_dirs[i].fh != INVALID_HANDLE_VALUE) FindClose(g_dirs[i].fh);
    g_dirs[i].used = 0;
    return 0;
}

/* ------------------------------------------------------------------ UMD drive */

u32 umd_DriveStat(CPU *c) { return 0x32; }      /* present, initialised, readable */
u32 umd_Zero(CPU *c) { return 0; }
u32 umd_One(CPU *c) { return 1; }
