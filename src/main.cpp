// ChunkSched 0.8.3 - nice + affinity adaptif untuk worker thread, tanpa hook
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <ctype.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

extern "C" int __android_log_print(int, const char *, const char *, ...);

#define EXPORT extern "C" __attribute__((visibility("default")))
#define MAXT 256
#define MAXHOT 16

struct Cfg {
  int enabled, nice, poll_ms, load_high, load_low, hold_ms, spike_pct, protect_io, log_level,
      pin, thermal, limit_c;
};
struct Ch { uint64_t start; int tid, orig, set; bool pinned; cpu_set_t mask; };
struct Hot { uint64_t wait; int tid; };
// sama dengan PLModInfo di preloader LeviLauncher (pl/legacy/LegacyMod.h)
struct ModInfo {
  uint32_t size;
  const char *mod_id, *display_name, *author, *version, *entry_path, *entry_file_name,
      *library_path, *icon_path, *manifest_path, *mod_root_path;
};

static Cfg cfg;
static Ch ch[MAXT];
static Hot hot[MAXHOT];
static int nch, nhot, ncpu, heat, task_fd = -1;
static cpu_set_t little, all_cpus;
static bool has_little, engaged, used_pin, thermal_dead, overload;
static uint64_t first_tick;
static uint32_t used_nice;  // bit n = mod pernah memberi nice n
static char g_mod_root[384], g_conf_path[512], g_log_path[512];
static pthread_t thr;
static pthread_mutex_t mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv;
static bool running, stopping;

__attribute__((format(printf, 2, 3))) static void say(int level, const char *fmt, ...) {
  if (level > cfg.log_level) return;
  char msg[400];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(msg, sizeof msg, fmt, ap);
  va_end(ap);
  __android_log_print(level ? 4 : 6, "ChunkSched", "%s", msg);
  int fd = open(g_log_path, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0664);
  if (fd < 0) return;
  struct stat st;
  if (!fstat(fd, &st) && st.st_size > 128 * 1024 && ftruncate(fd, 0)) { close(fd); return; }
  dprintf(fd, "%ld %s\n", (long)time(NULL), msg);
  close(fd);
}

static double now() {
  timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec + t.tv_nsec / 1e9;
}

static double proc_cpu() {
  timespec t;
  clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t);
  return t.tv_sec + t.tv_nsec / 1e9;
}

static ssize_t read_at(int dirfd, const char *path, char *b, size_t n) {
  int fd = openat(dirfd, path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return -1;
  ssize_t r = read(fd, b, n - 1);
  close(fd);
  if (r >= 0) b[r] = 0;
  return r;
}

static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

static void update_log_path() {
  snprintf(g_log_path, sizeof g_log_path, "%s", g_conf_path);
  char *slash = strrchr(g_log_path, '/');
  if (slash) {
    snprintf(slash + 1, sizeof(g_log_path) - (size_t)(slash + 1 - g_log_path), "chunksched.log");
  }
}

static const char DEFAULT_CONF[] =
    "enabled=1\n"
    "nice=3\n"
    "poll_ms=400\n"
    "load_high=250\n"
    "load_low=170\n"
    "hold_ms=1600\n"
    "spike_pct=22\n"
    "protect_io=1\n"
    "pin_little_cores=1\n"
    "thermal_guard=1\n"
    "thermal_limit_c=42\n"
    "log_level=0\n";

// <mod_dir>: folder mod dari launcher; kalau tidak ada, folder tempat .so berada.
// LeviLauncher memuat salinan .so di cache tanpa folder config, jadi dladdr hanya cadangan.
static bool mod_config_path(char *out, size_t n) {
  if (g_mod_root[0]) {
    snprintf(out, n, "%s/config/chunksched.conf", g_mod_root);
    return true;
  }
  Dl_info di;
  if (!dladdr((void *)&mod_config_path, &di) || !di.dli_fname) return false;
  const char *slash = strrchr(di.dli_fname, '/');
  if (!slash) return false;
  snprintf(out, n, "%.*s/config/chunksched.conf", (int)(slash - di.dli_fname), di.dli_fname);
  return true;
}

static void write_default_cfg(const char *path) {
  char dir[sizeof g_conf_path];
  snprintf(dir, sizeof dir, "%s", path);
  char *slash = strrchr(dir, '/');
  if (!slash) return;
  *slash = 0;
  if (mkdir(dir, 0775) && errno != EEXIST) return;
  int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0664);
  if (fd < 0) return;
  ssize_t len = sizeof DEFAULT_CONF - 1;
  if (write(fd, DEFAULT_CONF, len) != len) unlink(path);
  close(fd);
}

static void resolve_config() {
  static const char *const fallback[] = {
      "/storage/emulated/0/Android/media/com.mojang.minecraftpe/games/com.mojang/minecraft/1.26.71.1/mods/ChunkSched/config/chunksched.conf",
      "/storage/emulated/0/Android/media/com.mojang.minecraftpe/mods/ChunkSched/config/chunksched.conf",
      "/storage/emulated/0/Android/data/com.mojang.minecraftpe/files/games/com.mojang/mods/ChunkSched/config/chunksched.conf"};
  char own[sizeof g_conf_path] = "";
  bool have_own = mod_config_path(own, sizeof own);
  const char *found = have_own && !access(own, R_OK) ? own : NULL;
  for (const char *p : fallback)
    if (!found && !access(p, R_OK)) found = p;
  if (!found && have_own) write_default_cfg(own);
  snprintf(g_conf_path, sizeof g_conf_path, "%s", found ? found : own);
}

static void load_cfg() {
  cfg = {1, 3, 400, 250, 170, 1600, 22, 1, 0, 1, 1, 42};
  resolve_config();
  update_log_path();
  FILE *f = fopen(g_conf_path, "re");
  if (!f) { say(0, "config tidak terbaca: %s (pakai bawaan)", strerror(errno)); return; }
  static const struct { const char *key; int Cfg::*field; int lo, hi; } keys[] = {
      {"enabled", &Cfg::enabled, 0, 1},       {"nice", &Cfg::nice, 1, 10},
      {"poll_ms", &Cfg::poll_ms, 100, 5000},  {"load_high", &Cfg::load_high, 20, 1600},
      {"load_low", &Cfg::load_low, 10, 1600}, {"hold_ms", &Cfg::hold_ms, 0, 60000},
      {"spike_pct", &Cfg::spike_pct, 0, 90},  {"protect_io", &Cfg::protect_io, 0, 1},
      {"log_level", &Cfg::log_level, 0, 2},   {"pin_little_cores", &Cfg::pin, 0, 1},
      {"thermal_guard", &Cfg::thermal, 0, 1}, {"thermal_limit_c", &Cfg::limit_c, 30, 90}};
  char line[128], key[32];
  int val;
  while (fgets(line, sizeof line, f)) {
    if (sscanf(line, " %31[a-z_] = %d", key, &val) != 2) continue;
    for (const auto &k : keys)
      if (!strcmp(key, k.key)) cfg.*k.field = clampi(val, k.lo, k.hi);
  }
  fclose(f);
  if (cfg.load_low >= cfg.load_high) cfg.load_low = cfg.load_high * 7 / 10;
  say(0, "config: %s", g_conf_path);
}

static void detect_little() {
  ncpu = (int)sysconf(_SC_NPROCESSORS_CONF);
  if (ncpu > CPU_SETSIZE) ncpu = CPU_SETSIZE;
  long freq[CPU_SETSIZE] = {0}, mn = 0, mx = 0;
  CPU_ZERO(&little);
  CPU_ZERO(&all_cpus);
  for (int i = 0; i < ncpu; i++) {
    CPU_SET(i, &all_cpus);
    char p[96], b[32];
    snprintf(p, sizeof p, "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", i);
    if (read_at(AT_FDCWD, p, b, sizeof b) <= 0) continue;
    freq[i] = atol(b);
    if (freq[i] > 0 && (!mn || freq[i] < mn)) mn = freq[i];
    if (freq[i] > mx) mx = freq[i];
  }
  has_little = mn && mx > mn;
  for (int i = 0; has_little && i < ncpu; i++)
    if (freq[i] == mn) CPU_SET(i, &little);
}

static bool read_long(const char *path, long *v) {
  char b[32], *end;
  if (read_at(AT_FDCWD, path, b, sizeof b) <= 0) return false;
  *v = strtol(b, &end, 10);
  return end != b;
}

// Derajat C, 0 = gagal. Dua kali gagal berturut-turut mematikan pemantauan selama sesi ini.
static int thermal_c() {
  static int fails;
  long v;
  if (read_long("/sys/class/power_supply/battery/temp", &v)) {  // satuan 0,1 C
    fails = 0;
    return (int)(v / 10);
  }
  if (read_long("/sys/class/thermal/thermal_zone0/temp", &v)) {  // umumnya mili-C
    fails = 0;
    return (int)(v >= 1000 ? v / 1000 : v);
  }
  if (++fails >= 2) thermal_dead = true;
  return 0;
}

struct Th { uint64_t start; int nice; char name[16]; };

static bool read_thread(int tid, Th *t) {
  char p[32], b[512];
  snprintf(p, sizeof p, "%d/stat", tid);
  if (read_at(task_fd, p, b, sizeof b) <= 0) return false;
  char *a = strchr(b, '('), *z = strrchr(b, ')');
  if (!a || !z || z < a || z[1] != ' ') return false;
  size_t len = z - a - 1;
  if (len > 15) len = 15;
  memcpy(t->name, a + 1, len);
  t->name[len] = 0;
  char *s = z + 2;
  for (int field = 3; s && *s; field++) {
    if (field == 19) t->nice = atoi(s);
    else if (field == 22) { t->start = strtoull(s, NULL, 10); return true; }
    s = strchr(s, ' ');
    if (s) s++;
  }
  return false;
}
template <size_t N> static bool has_any(const char *name, const char *const (&keys)[N]) {
  for (const char *k : keys)
    if (strcasestr(name, k)) return true;
  return false;
}

static bool is_main_render(const char *n, int tid) {
  static const char *const keys[] = {"main", "render", "glthread", "rhi", "vulkan",
                                     "gfx", "bgfx", "shader", "swapchain", "present"};
  return tid == getpid() || has_any(n, keys);
}

// 0 = jangan disentuh, 1 = worker umum, 2 = worker berat (chunk/terrain)
static int worker_tier(const char *n, int tid) {
  static const char *const ignored[] = {"audio", "opensl", "aaudio", "raknet", "binder", "jit",
                                        "heaptask", "finalizer", "hwui", "mali", "adreno"};
  static const char *const heavy[] = {"chunk", "gen", "terrain", "light"};
  static const char *const general[] = {"worker", "task", "pool"};
  if (tid == gettid() || has_any(n, ignored) || is_main_render(n, tid)) return 0;
  if (cfg.protect_io && (strstr(n, "IO") || strcasestr(n, "save") || strcasestr(n, "leveldb")))
    return 0;
  return has_any(n, heavy) ? 2 : has_any(n, general) ? 1 : 0;
}

static void restore_one(const Ch &c, const Th &t) {
  if (t.nice == c.set && t.nice != c.orig && setpriority(PRIO_PROCESS, c.tid, c.orig))
    say(0, "gagal mengembalikan nice %s: %s", t.name, strerror(errno));
  if (c.pinned && sched_setaffinity(c.tid, sizeof(cpu_set_t), &c.mask))
    sched_setaffinity(c.tid, sizeof(cpu_set_t), &all_cpus);
}

// Thread baru mewarisi nice/affinity induknya; batalkan warisan dari mod.
static void undo_inherited(int tid, const Th &t) {
  if (!first_tick || t.start < first_tick) return;
  if (t.nice > 0 && (used_nice >> t.nice & 1)) setpriority(PRIO_PROCESS, tid, 0);
  cpu_set_t m;
  if (used_pin && !sched_getaffinity(tid, sizeof m, &m) && CPU_EQUAL(&m, &little))
    sched_setaffinity(tid, sizeof(cpu_set_t), &all_cpus);
}

static void restore_all() {
  for (int i = 0; i < nch; i++) {
    Th t;
    if (read_thread(ch[i].tid, &t) && t.start == ch[i].start) restore_one(ch[i], t);
  }
  nch = 0;
  DIR *d = first_tick ? opendir("/proc/self/task") : NULL;
  while (d) {
    dirent *e = readdir(d);
    if (!e) break;
    int tid = atoi(e->d_name);
    Th t;
    if (tid > 0 && tid != gettid() && read_thread(tid, &t)) undo_inherited(tid, t);
  }
  if (d) closedir(d);
  first_tick = 0;
  engaged = used_pin = false;
  used_nice = 0;
}

// Lepas thread yang sudah dilacak tetapi namanya berubah jadi bukan worker.
static void release(int tid, const Th &t) {
  for (int i = 0; i < nch; i++)
    if (ch[i].tid == tid && ch[i].start == t.start) {
      restore_one(ch[i], t);
      ch[i] = ch[--nch];
      return;
    }
}

static void apply(int tid, const Th &t, int tier) {
  int want = cfg.nice + (tier == 2 ? 2 : 0) + (heat ? 2 : 0);
  if (want > 15) want = 15;
  Ch *c = NULL;
  for (int i = 0; i < nch; i++)
    if (ch[i].tid == tid && ch[i].start == t.start) c = &ch[i];
  if (!c) {
    if (nch == MAXT) return;
    c = &ch[nch];
    *c = Ch{t.start, tid, t.nice, t.nice, false, {}};
    if (sched_getaffinity(tid, sizeof(cpu_set_t), &c->mask)) c->mask = all_cpus;
    if (first_tick && t.start >= first_tick) {  // nilai warisan bukan nilai asli
      if (t.nice > 0 && (used_nice >> t.nice & 1)) c->orig = 0;
      if (used_pin && CPU_EQUAL(&c->mask, &little)) { c->mask = all_cpus; c->pinned = true; }
    }
    nch++;
    if (!first_tick) {
      timespec ts;
      clock_gettime(CLOCK_BOOTTIME, &ts);
      first_tick = (uint64_t)((ts.tv_sec + ts.tv_nsec / 1e9) * sysconf(_SC_CLK_TCK));
    }
  }
  if (c->orig >= 0 && t.nice == c->set) {
    int target = want > c->orig ? want : c->orig;
    if (target != c->set && !setpriority(PRIO_PROCESS, tid, target)) {
      c->set = target;
      if (target != c->orig) used_nice |= 1u << target;
      say(2, "nice %d tier %d: %s (%d)", target, tier, t.name, tid);
    }
  }
  if (cfg.pin && has_little && (heat || (overload && tier == 2))) {
    if (!sched_setaffinity(tid, sizeof(cpu_set_t), &little)) c->pinned = used_pin = true;
  } else if (c->pinned && (!sched_setaffinity(tid, sizeof(cpu_set_t), &c->mask) ||
                           !sched_setaffinity(tid, sizeof(cpu_set_t), &all_cpus))) {
    c->pinned = false;
  }
}

static void scan(DIR *d) {
  Hot old[MAXHOT];
  int nold = nhot, keep = 0;
  memcpy(old, hot, sizeof hot);
  nhot = 0;
  rewinddir(d);
  while (dirent *e = readdir(d)) {
    int tid = atoi(e->d_name);
    Th t;
    if (tid <= 0 || !read_thread(tid, &t)) continue;
    int tier = worker_tier(t.name, tid);
    if (tier) {
      if (engaged) apply(tid, t, tier);
      continue;
    }
    release(tid, t);
    if (!is_main_render(t.name, tid)) continue;
    undo_inherited(tid, t);
    if (nhot < MAXHOT) {
      hot[nhot] = {UINT64_MAX, tid};
      for (int i = 0; i < nold; i++)
        if (old[i].tid == tid) hot[nhot].wait = old[i].wait;
      nhot++;
    }
  }
  for (int i = 0; i < nch; i++) {
    Th t;
    if (read_thread(ch[i].tid, &t) && t.start == ch[i].start) ch[keep++] = ch[i];
  }
  nch = keep;
}

static double main_delay(double dt) {
  double worst = 0;
  for (int i = 0; i < nhot; i++) {
    char p[32], b[96], *s;
    snprintf(p, sizeof p, "%d/schedstat", hot[i].tid);
    if (read_at(task_fd, p, b, sizeof b) <= 0 || !(s = strchr(b, ' '))) continue;
    uint64_t w = strtoull(s + 1, NULL, 10);
    if (hot[i].wait != UINT64_MAX && w >= hot[i].wait) {
      double pct = (w - hot[i].wait) / 1e7 / dt;
      if (pct > worst) worst = pct;
    }
    hot[i].wait = w;
  }
  return worst;
}

static bool wait_ms(int ms) {
  timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  ts.tv_sec += ms / 1000;
  ts.tv_nsec += (ms % 1000) * 1000000L;
  if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
  pthread_mutex_lock(&mtx);
  while (!stopping && !pthread_cond_timedwait(&cv, &mtx, &ts)) {}
  bool go = !stopping;
  pthread_mutex_unlock(&mtx);
  return go;
}

static uint64_t conf_stamp() {
  struct stat st;
  if (stat(g_conf_path, &st)) return 0;
  return (uint64_t)st.st_mtim.tv_sec * 1000000000u + st.st_mtim.tv_nsec + st.st_size;
}

static bool can_restore() {
  if (setpriority(PRIO_PROCESS, 0, 5)) return false;
  return !setpriority(PRIO_PROCESS, 0, 0);
}

static void *worker(void *) {
  pthread_setname_np(pthread_self(), "chunksched");
  load_cfg();
  uint64_t stamp = conf_stamp();
  DIR *d = opendir("/proc/self/task");
  if (!d) { say(0, "gagal membuka /proc/self/task"); return NULL; }
  task_fd = dirfd(d);
  if (!can_restore()) {
    say(0, "prioritas tidak bisa dipulihkan di perangkat ini, mod berhenti");
    closedir(d);
    return NULL;
  }
  detect_little();
  say(1, "v0.8.3 mulai, core LITTLE=%d/%d, thermal=%s",
      has_little ? CPU_COUNT(&little) : 0, ncpu, cfg.thermal && !thermal_dead ? "aktif" : "nonaktif");
  double last = now(), cpu = proc_cpu(), scanned = 0, checked = 0, busy = last;
  while (wait_ms(cfg.poll_ms)) {
    uint64_t s = conf_stamp();
    if (s && s != stamp) {
      stamp = s;
      restore_all();
      load_cfg();
      say(1, "config dimuat ulang");
      checked = 0;
    }
    double t = now(), c = proc_cpu(), dt = t - last;
    if (dt <= 0) continue;
    double load = (c - cpu) * 100 / dt;
    last = t;
    cpu = c;
    if (!cfg.enabled) {
      if (engaged) restore_all();
      continue;
    }
    bool rescan = false;
    if (!cfg.thermal || thermal_dead) heat = 0;
    else if (t - checked >= 3) {
      checked = t;
      int temp = thermal_c();
      if (thermal_dead) {
        rescan = heat != 0;
        heat = 0;
        say(0, "sensor suhu tidak terbaca, thermal_guard dimatikan");
      } else if (temp > 0) {
        int h = temp >= cfg.limit_c || (heat && temp >= cfg.limit_c - 1);
        if (h != heat) { heat = h; rescan = true; say(1, "suhu %d C, thermal %s", temp, h ? "AKTIF" : "normal"); }
      }
    }
    // masuk di load_high+60, keluar di bawah load_high+30 supaya pin tidak bolak-balik
    bool over = load >= cfg.load_high + (overload ? 30 : 60);
    if (over != overload) { overload = over; rescan = true; }
    double delay = cfg.spike_pct ? main_delay(dt) : 0;
    bool spike = cfg.spike_pct && delay >= cfg.spike_pct;
    if (spike || load > cfg.load_low) busy = t;
    if (!engaged && (spike || load >= cfg.load_high)) {
      engaged = rescan = true;
      busy = t;
      say(1, "AKTIF: CPU %.0f%%, antre %.0f%%", load, delay);
    } else if (engaged && !spike && load <= cfg.load_low && (t - busy) * 1000 >= cfg.hold_ms) {
      restore_all();
      say(1, "LEPAS: CPU %.0f%%", load);
    }
    if (rescan || t - scanned >= (engaged ? 1.0 : 5.0)) {
      scan(d);
      scanned = t;
    }
  }
  restore_all();
  closedir(d);
  task_fd = -1;
  return NULL;
}

static void start() {
  pthread_mutex_lock(&mtx);
  if (!running) {
    pthread_condattr_t a;
    pthread_condattr_init(&a);
    pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
    pthread_cond_init(&cv, &a);
    pthread_condattr_destroy(&a);
    stopping = false;
    running = !pthread_create(&thr, NULL, worker, NULL);
  }
  pthread_mutex_unlock(&mtx);
}

static void stop() {
  pthread_mutex_lock(&mtx);
  bool was = running;
  stopping = true;
  running = false;
  if (was) pthread_cond_signal(&cv);
  pthread_mutex_unlock(&mtx);
  if (was) pthread_join(thr, NULL);
}

__attribute__((constructor)) static void on_load() { start(); }

EXPORT bool PLMod_Load(void *, const ModInfo *mi) {
  if (mi && mi->size >= sizeof(ModInfo) && mi->mod_root_path && mi->mod_root_path[0] == '/' &&
      strlen(mi->mod_root_path) < sizeof g_mod_root) {
    stop();  // worker dari constructor belum tahu folder mod, mulai ulang
    snprintf(g_mod_root, sizeof g_mod_root, "%s", mi->mod_root_path);
    start();
  }
  return true;
}
EXPORT bool PLMod_Enable() { start(); return true; }
EXPORT bool PLMod_Disable() { stop(); return true; }
EXPORT bool PLMod_Unload() { stop(); return true; }
