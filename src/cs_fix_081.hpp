// ChunkSched 0.8.1: lokasi config + sensor thermal tanpa akses battery
#pragma once
#include <android/log.h>
#include <dirent.h>
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

namespace cs081 {

static const char* const kMedia =
    "/storage/emulated/0/Android/media/org.levimc.launcher/minecraft";
static const char* const kCache =
    "/data/user/0/org.levimc.launcher/cache/native_mods";
static const char* const kData =
    "/storage/emulated/0/Android/data/org.levimc.launcher/files/"
    "mods/ChunkSched/config/chunksched.conf";

static FILE* try_version(const char* root, const char* ver, char* out, size_t n) {
    int len = snprintf(out, n, "%s/%s/mods/ChunkSched/config/chunksched.conf",
                       root, ver);
    if (len < 0 || (size_t)len >= n) return nullptr;
    return fopen(out, "re");
}

static FILE* scan(const char* root, char* out, size_t n) {
    DIR* d = opendir(root);
    if (!d) return nullptr;
    FILE* f = nullptr;
    while (!f) {
        dirent* e = readdir(d);
        if (!e) break;
        if (e->d_name[0] == '.') continue;
        f = try_version(root, e->d_name, out, n);
    }
    closedir(d);
    return f;
}

// Versi yang sedang jalan, diambil dari path .so sendiri
static bool own_version(char* out, size_t n) {
    Dl_info info{};
    if (!dladdr(reinterpret_cast<const void*>(kMedia), &info) || !info.dli_fname)
        return false;
    const char* p = strstr(info.dli_fname, "/native_mods/");
    if (!p) return false;
    p += strlen("/native_mods/");
    const char* end = strchr(p, '/');
    if (!end || (size_t)(end - p) >= n) return false;
    memcpy(out, p, end - p);
    out[end - p] = '\0';
    return true;
}

// Pengganti fopen() di load_config(). Pemanggil wajib fclose().
static FILE* open_config(char* path, size_t n) {
    FILE* f = nullptr;
    char ver[64];
    if (own_version(ver, sizeof ver)) {
        f = try_version(kMedia, ver, path, n);
        if (!f) f = try_version(kCache, ver, path, n);
    }
    if (!f) f = scan(kMedia, path, n);
    if (!f) f = scan(kCache, path, n);
    if (!f) {
        snprintf(path, n, "%s", kData);
        f = fopen(path, "re");
    }
    if (f)
        __android_log_print(ANDROID_LOG_INFO, "ChunkSched",
                            "config dimuat: %s", path);
    return f;
}

static char g_zone[64] = "";

static int read_temp_c(const char* path) {  // -1 = tidak valid
    FILE* f = fopen(path, "re");
    if (!f) return -1;
    long v = 0;
    bool ok = fscanf(f, "%ld", &v) == 1 && v > 0;
    fclose(f);
    if (!ok) return -1;
    return (int)(v >= 1000 ? v / 1000 : v);
}

// Panggil SEKALI saat startup
static bool thermal_init() {
    for (int i = 0; i <= 20; ++i) {
        char p[64];
        snprintf(p, sizeof p, "/sys/class/thermal/thermal_zone%d/temp", i);
        if (access(p, R_OK) != 0) continue;
        int c = read_temp_c(p);
        if (c < 0) continue;
        snprintf(g_zone, sizeof g_zone, "%s", p);
        __android_log_print(ANDROID_LOG_INFO, "ChunkSched",
                            "sensor thermal: %s (%d C)", p, c);
        return true;
    }
    return false;  // diam: Thermal Guard nonaktif
}

// Dipakai di loop Thermal Guard; -1 = lewati
static int thermal_c() { return g_zone[0] ? read_temp_c(g_zone) : -1; }

}  // namespace cs081
