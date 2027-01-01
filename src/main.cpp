// ChunkSched 0.9.3 - nice + affinity adaptif untuk thread render dan worker, tanpa hook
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
#define MAXHOT 32
#define MAXREM 32
#define FREEZE_NICE 14
#define BURST_S 0.4      // lama freeze worker berat setelah lonjakan antrean
#define BURST_GAP_S 0.8  // jeda minimum sebelum freeze lagi, supaya chunk tidak macet terus
#define PROFILE_DWELL_S 1.5  // lama minimum sebuah profil bertahan setelah berganti
#define MAXSNAP 512
#define TOPN 10
#define TOP_EVERY_S 10  // jarak antar laporan thread tersibuk (log_level=2)

struct Cfg {
  int enabled, nice, render_nice, poll_ms, load_high, load_low, hold_ms, spike_pct, freeze,
      protect_io, log_level, pin, pin_big, thermal, limit_c;
};
// tier: 0 = thread utama/render, 1 = worker umum, 2 = worker berat
struct Ch { uint64_t start; int tid, orig, set, tier; bool pinned; cpu_set_t mask; uint32_t seen; };
struct Hot { uint64_t wait, cpu; int tid; };
struct Snap { uint64_t start, cpu; int tid; };
struct Rem { uint64_t start; int tid; };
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
static uint32_t scan_gen;  // nomor putaran scan(); Ch::seen == scan_gen berarti thread terlihat di putaran ini
static int render_floor = -10;  // nice render terendah yang belum ditolak kernel
static cpu_set_t little, big, all_cpus;
static bool has_little, has_big, engaged, used_pin, used_big, thermal_dead;
static bool overload, render_bound, loading;
static double burst_end, burst_ready;  // burst_end 0 = tidak sedang freeze
static double smooth_usage, profile_until;  // EMA pemakaian CPU render, batas tahan profil
static uint64_t first_tick;
static Snap snap[MAXSNAP];
static int nsnap;
// Worker streaming yang pernah terlihat bernama "Streaming Pool"/"Chunk". Bedrock 1.26.71.1
// kemudian menamai ulang mereka jadi "Thread-<n>", jadi identitasnya (tid, start) diingat
// di sini dan tidak ikut dihapus oleh restore_all().
static Rem remembered_workers[MAXREM];
static int nrem, rem_next;
static double snap_at;  // 0 = belum ada titik awal laporan
static uint32_t used_nice, used_boost;  // bit n = mod pernah memberi nice n / -n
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
    "render_nice=0\n"
    "poll_ms=500\n"
    "load_high=235\n"
    "load_low=160\n"
    "hold_ms=2000\n"
    "spike_pct=20\n"
    "freeze_on_spike=0\n"
    "protect_io=1\n"
    "pin_little_cores=1\n"
    "pin_render_big_cores=1\n"
    "thermal_guard=0\n"
    "thermal_limit_c=45\n"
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
  cfg = {1, 3, 0, 500, 235, 160, 2000, 20, 0, 1, 0, 1, 1, 0, 45};
  resolve_config();
  update_log_path();
  FILE *f = fopen(g_conf_path, "re");
  if (!f) { say(0, "config tidak terbaca: %s (pakai bawaan)", strerror(errno)); return; }
  static const struct { const char *key; int Cfg::*field; int lo, hi; } keys[] = {
      {"enabled", &Cfg::enabled, 0, 1},       {"nice", &Cfg::nice, 1, 10},
      {"render_nice", &Cfg::render_nice, -10, 0},
      {"poll_ms", &Cfg::poll_ms, 100, 5000},  {"load_high", &Cfg::load_high, 20, 1600},
      {"load_low", &Cfg::load_low, 10, 1600}, {"hold_ms", &Cfg::hold_ms, 0, 60000},
      {"spike_pct", &Cfg::spike_pct, 0, 90},  {"freeze_on_spike", &Cfg::freeze, 0, 1},
      {"protect_io", &Cfg::protect_io, 0, 1}, {"log_level", &Cfg::log_level, 0, 2},
      {"pin_little_cores", &Cfg::pin, 0, 1},  {"pin_render_big_cores", &Cfg::pin_big, 0, 1},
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

static void detect_cores() {
  ncpu = (int)sysconf(_SC_NPROCESSORS_CONF);
  if (ncpu > CPU_SETSIZE) ncpu = CPU_SETSIZE;
  long freq[CPU_SETSIZE] = {0}, mn = 0, mx = 0;
  CPU_ZERO(&little);
  CPU_ZERO(&big);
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
  has_little = has_big = mn && mx > mn;
  for (int i = 0; has_little && i < ncpu; i++) {
    if (freq[i] == mn) CPU_SET(i, &little);
    if (freq[i] == mx) CPU_SET(i, &big);
  }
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

struct Th { uint64_t start, cpu; int nice, core; char name[16]; };  // cpu = utime + stime

// want_core: parse sampai field 39 (core terakhir) hanya untuk laporan diagnosa; jalur biasa
// berhenti di field 22 (start), jadi tidak menelusuri belasan field yang tidak dipakai.
static bool read_thread(int tid, Th *t, bool want_core = false) {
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
  t->cpu = 0;
  t->nice = 0;
  t->core = -1;  // core terakhir tempat thread berjalan
  bool ok = false;
  for (int field = 3; s && *s; field++) {
    if (field == 14 || field == 15) t->cpu += strtoull(s, NULL, 10);
    else if (field == 19) t->nice = atoi(s);
    else if (field == 22) {
      t->start = strtoull(s, NULL, 10);
      ok = true;
      if (!want_core) break;
    }
    else if (field == 39) { t->core = atoi(s); break; }
    s = strchr(s, ' ');
    if (s) s++;
  }
  return ok;
}
template <size_t N> static bool has_any(const char *name, const char *const (&keys)[N]) {
  for (const char *k : keys)
    if (strcasestr(name, k)) return true;
  return false;
}

// Thread utama proses (tid == pid) milik launcher, bukan thread render Minecraft
// ("MINECRAFT MAIN"), jadi tidak pernah dianggap render. Begitu juga thread milik launcher
// dan RenderThread UI Android.
static bool is_main_render(const char *n, int tid) {
  static const char *const launcher[] = {"levimc", "launcher", "RenderThread"};
  static const char *const keys[] = {"main", "render", "glthread", "rhi", "vulkan",
                                     "gfx", "bgfx", "shader", "swapchain", "present"};
  if (tid == getpid() || has_any(n, launcher)) return false;
  return has_any(n, keys);
}

static bool is_remembered(int tid, uint64_t start) {
  for (int i = 0; i < nrem; i++)
    if (remembered_workers[i].tid == tid && remembered_workers[i].start == start) return true;
  return false;
}

// Catat thread streaming. Kalau tabel penuh, pakai slot thread yang sudah mati lebih dulu,
// baru menimpa yang tertua, supaya 4 worker streaming tidak tergusur thread "Chunk" sesaat.
static void remember_worker(int tid, uint64_t start) {
  if (is_remembered(tid, start)) return;
  if (nrem < MAXREM) {
    remembered_workers[nrem++] = {start, tid};
    return;
  }
  for (int i = 0; i < nrem; i++) {
    Th t;
    if (!read_thread(remembered_workers[i].tid, &t) || t.start != remembered_workers[i].start) {
      remembered_workers[i] = {start, tid};
      return;
    }
  }
  remembered_workers[rem_next] = {start, tid};
  rem_next = (rem_next + 1) % MAXREM;
}

// 0 = jangan disentuh, 1 = worker umum, 2 = worker berat (chunk/terrain/streaming)
static int worker_tier(const char *n, int tid, uint64_t start) {
  static const char *const ignored[] = {"audio", "opensl", "aaudio", "raknet", "binder", "jit",
                                        "heaptask", "finalizer", "hwui", "mali", "adreno",
                                        "okhttp", "asynctask"};
  static const char *const streaming[] = {"streaming pool", "chunk"};
  static const char *const heavy[] = {"chunk", "gen", "terrain", "light"};
  static const char *const general[] = {"worker", "task", "pool"};
  if (tid == gettid() || tid == getpid() || has_any(n, ignored) || is_main_render(n, tid))
    return 0;
  if (cfg.protect_io && (strstr(n, "IO") || strcasestr(n, "save") || strcasestr(n, "leveldb")))
    return 0;
  if (has_any(n, streaming)) {
    remember_worker(tid, start);
    return 2;
  }
  if (is_remembered(tid, start)) return 2;  // sudah ganti nama, mis. "Thread-12"
  return has_any(n, heavy) ? 2 : has_any(n, general) ? 1 : 0;
}

static void restore_one(const Ch &c, const Th &t) {
  if (t.nice == c.set && t.nice != c.orig && setpriority(PRIO_PROCESS, c.tid, c.orig))
    say(0, "gagal mengembalikan nice %s: %s", t.name, strerror(errno));
  if (c.pinned && sched_setaffinity(c.tid, sizeof(cpu_set_t), &c.mask))
    sched_setaffinity(c.tid, sizeof(cpu_set_t), &all_cpus);
}

// Nice negatif juga dipakai Android sendiri (mis. -2 = foreground), jadi dianggap warisan
// hanya kalau affinity-nya ikut terwarisi (bila pin big memang dipakai).
static bool inherited_nice(int nice, bool on_big) {
  if (nice > 0) return used_nice >> nice & 1;
  return nice < 0 && (used_boost >> -nice & 1) && (on_big || !used_big);
}

// Thread baru mewarisi nice/affinity induknya; batalkan warisan dari mod.
static void undo_inherited(int tid, const Th &t) {
  if (!first_tick || t.start < first_tick) return;
  cpu_set_t m;
  bool got = (used_pin || used_big) && !sched_getaffinity(tid, sizeof m, &m);
  bool on_big = got && used_big && CPU_EQUAL(&m, &big);
  if (inherited_nice(t.nice, on_big)) setpriority(PRIO_PROCESS, tid, 0);
  if (on_big || (got && used_pin && CPU_EQUAL(&m, &little)))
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
  engaged = used_pin = used_big = false;
  used_nice = used_boost = 0;
  burst_end = 0;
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

static int worker_nice(int tier) {
  int want = cfg.nice + (tier == 2 ? 2 : 0) + (heat ? 2 : 0) - (loading ? 2 : 0);
  if (tier == 2 && burst_end && want < FREEZE_NICE) want = FREEZE_NICE;
  return clampi(want, 0, 15);
}

// Untuk thread render: kalau RLIMIT_NICE menolak, naik satu tingkat ke arah 0. Batas yang
// ditolak diingat, jadi tidak dicoba ulang dan tidak membanjiri log.
static void set_nice(Ch &c, int target, const char *name) {
  while (setpriority(PRIO_PROCESS, c.tid, target)) {
    if (c.tier || (errno != EACCES && errno != EPERM) || target >= c.orig) return;
    render_floor = ++target;
    say(1, "nice %d ditolak, thread render memakai minimal %d", target - 1, target);
    if (target == c.set) return;
  }
  c.set = target;
  if (target != c.orig) {
    if (target > 0) used_nice |= 1u << target;
    else if (target < 0) used_boost |= 1u << -target;
  }
  say(2, "nice %d tier %d: %s (%d)", target, c.tier, name, c.tid);
}

static void apply(int tid, const Th &t, int tier) {
  Ch *c = NULL;
  for (int i = 0; i < nch; i++)
    if (ch[i].tid == tid && ch[i].start == t.start) c = &ch[i];
  if (!c) {
    if (nch == MAXT) return;
    c = &ch[nch];
    *c = Ch{t.start, tid, t.nice, t.nice, tier, false, {}, scan_gen};
    if (sched_getaffinity(tid, sizeof(cpu_set_t), &c->mask)) c->mask = all_cpus;
    if (first_tick && t.start >= first_tick) {  // nilai warisan bukan nilai asli
      bool on_big = used_big && CPU_EQUAL(&c->mask, &big);
      if (inherited_nice(t.nice, on_big)) c->orig = 0;
      if (on_big || (used_pin && CPU_EQUAL(&c->mask, &little))) { c->mask = all_cpus; c->pinned = true; }
    }
    nch++;
    if (!first_tick) {
      timespec ts;
      clock_gettime(CLOCK_BOOTTIME, &ts);
      first_tick = (uint64_t)((ts.tv_sec + ts.tv_nsec / 1e9) * sysconf(_SC_CLK_TCK));
    }
  }
  c->seen = scan_gen;
  c->tier = tier;  // thread baru bisa berganti nama: render <-> worker
  bool render = !tier;
  if (t.nice == c->set) {  // jangan timpa perubahan dari game/sistem
    int target = c->orig;
    if (render) {  // tidak pernah menurunkan prioritas asli
      int want = cfg.render_nice > render_floor ? cfg.render_nice : render_floor;
      if (want < target) target = want;
    } else if (c->orig >= 0) {
      int want = worker_nice(tier);
      if (want > target) target = want;
    }
    if (target != c->set) set_nice(*c, target, t.name);
  }
  bool pin = render ? cfg.pin_big && has_big
                    : cfg.pin && has_little &&
                          (heat || (tier == 2 && (burst_end || render_bound || (overload && !loading))));
  if (pin && !sched_setaffinity(tid, sizeof(cpu_set_t), render ? &big : &little)) {
    if (render && !c->pinned) say(2, "core big: %s (%d)", t.name, tid);
    c->pinned = true;
    if (render) used_big = true;
    else used_pin = true;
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
  scan_gen++;
  rewinddir(d);
  while (dirent *e = readdir(d)) {
    int tid = atoi(e->d_name);
    Th t;
    if (tid <= 0 || !read_thread(tid, &t)) continue;
    int tier = worker_tier(t.name, tid, t.start);
    bool render = !tier && is_main_render(t.name, tid);
    if (render && nhot < MAXHOT) {
      hot[nhot] = {UINT64_MAX, UINT64_MAX, tid};
      for (int i = 0; i < nold; i++)
        if (old[i].tid == tid) hot[nhot] = old[i];
      nhot++;
    }
    if (tier || render) {
      if (engaged) apply(tid, t, tier);
    } else {
      release(tid, t);
      undo_inherited(tid, t);
    }
  }
  // Thread yang baru saja diproses apply() pasti masih hidup. Hanya yang tidak terlihat di
  // putaran ini (mati, atau terlewat readdir) diperiksa ulang ke /proc sebelum dibuang.
  for (int i = 0; i < nch; i++) {
    Th t;
    if (ch[i].seen == scan_gen || (read_thread(ch[i].tid, &t) && t.start == ch[i].start))
      ch[keep++] = ch[i];
  }
  nch = keep;
}

// Nilai terbesar di antara thread utama/render, dalam persen dari dt:
// delay = waktu antre scheduler, usage = waktu CPU (100 = satu core penuh).
static void sample_render(double dt, double *delay, double *usage) {
  double hz = (double)sysconf(_SC_CLK_TCK);
  *delay = *usage = 0;
  for (int i = 0; i < nhot; i++) {
    Th t;
    if (read_thread(hot[i].tid, &t)) {
      if (hot[i].cpu != UINT64_MAX && t.cpu >= hot[i].cpu) {
        double pct = (t.cpu - hot[i].cpu) * 100 / hz / dt;
        if (pct > *usage) *usage = pct;
      }
      hot[i].cpu = t.cpu;
    }
    char p[32], b[96], *s;
    snprintf(p, sizeof p, "%d/schedstat", hot[i].tid);
    if (read_at(task_fd, p, b, sizeof b) <= 0 || !(s = strchr(b, ' '))) continue;
    uint64_t w = strtoull(s + 1, NULL, 10);
    if (hot[i].wait != UINT64_MAX && w >= hot[i].wait) {
      double pct = (w - hot[i].wait) / 1e7 / dt;
      if (pct > *delay) *delay = pct;
    }
    hot[i].wait = w;
  }
}

// Diagnosa: thread paling sibuk sejak laporan sebelumnya, cocok atau tidak dengan mod.
// Hanya membaca; tidak mengubah apa pun.
static void report_top(DIR *d, double t) {
  static Snap next[MAXSNAP];
  struct Row { double pct; int tid; Th th; } top[TOPN];
  int ntop = 0, nnext = 0, total = 0;
  double dt = t - snap_at, hz = (double)sysconf(_SC_CLK_TCK);
  rewinddir(d);
  while (dirent *e = readdir(d)) {
    int tid = atoi(e->d_name);
    Th th;
    if (tid <= 0 || !read_thread(tid, &th, true)) continue;
    total++;
    if (nnext < MAXSNAP) next[nnext++] = {th.start, th.cpu, tid};
    if (!snap_at) continue;  // putaran pertama hanya mencatat titik awal
    uint64_t before = 0;     // thread baru: seluruh CPU-nya terpakai di jendela ini
    for (int i = 0; i < nsnap; i++)
      if (snap[i].tid == tid && snap[i].start == th.start) { before = snap[i].cpu; break; }
    double pct = th.cpu >= before ? (th.cpu - before) * 100 / hz / dt : 0;
    if (pct < 1) continue;
    int i = ntop;
    while (i > 0 && top[i - 1].pct < pct) i--;
    if (i == TOPN) continue;
    if (ntop < TOPN) ntop++;
    memmove(&top[i + 1], &top[i], (size_t)(ntop - 1 - i) * sizeof top[0]);
    top[i] = {pct, tid, th};
  }
  if (snap_at) {
    say(2, "top %d dari %d thread, %.0f dtk terakhir (100%% = 1 core):", ntop, total, dt);
    for (int i = 0; i < ntop; i++) {
      const Row &r = top[i];
      int tier = worker_tier(r.th.name, r.tid, r.th.start);
      const char *role = tier == 2 ? "berat" : tier ? "worker"
                         : is_main_render(r.th.name, r.tid) ? "render" : "tidak disentuh";
      say(2, "top: %3.0f%% %s (%d) core %d nice %d, %s", r.pct, r.th.name, r.tid, r.th.core,
          r.th.nice, role);
    }
  }
  memcpy(snap, next, (size_t)nnext * sizeof snap[0]);
  nsnap = nnext;
  snap_at = t;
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

// Tidur sampai pengukuran berikutnya, atau lebih cepat kalau freeze berakhir dulu.
static int next_wait(double due) {
  if (burst_end && burst_end < due) due = burst_end;
  double ms = (due - now()) * 1000;
  return ms > 0 ? (int)ms + 1 : 1;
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
  detect_cores();
  say(1, "v0.9.3 mulai, core LITTLE=%d big=%d/%d, thermal=%s",
      has_little ? CPU_COUNT(&little) : 0, has_big ? CPU_COUNT(&big) : 0, ncpu,
      cfg.thermal && !thermal_dead ? "aktif" : "nonaktif");
  double last = now(), cpu = proc_cpu(), scanned = 0, checked = 0, busy = last;
  while (wait_ms(next_wait(last + cfg.poll_ms / 1000.0))) {
    uint64_t s = conf_stamp();
    if (s && s != stamp) {
      stamp = s;
      restore_all();
      load_cfg();
      say(1, "config dimuat ulang");
      checked = 0;
    }
    double t = now(), dt = t - last;
    bool rescan = false;
    if (burst_end && t >= burst_end) {  // freeze selesai, kembali ke nice normal
      burst_end = 0;
      rescan = true;
      say(2, "freeze selesai");
    }
    if (dt >= cfg.poll_ms / 1000.0) {  // bangun di akhir freeze saja tidak ikut mengukur
      double c = proc_cpu();
      double load = (c - cpu) * 100 / dt;
      last = t;
      cpu = c;
      // sebelum cek enabled, supaya bisa dibandingkan dengan mod dimatikan
      if (cfg.log_level < 2) snap_at = 0;
      else if (!snap_at || t - snap_at >= TOP_EVERY_S) report_top(d, t);
      if (!cfg.enabled) {
        if (engaged) restore_all();
        continue;
      }
      if (!cfg.thermal || thermal_dead) heat = 0;
      else if (t - checked >= 3) {
        checked = t;
        int temp = thermal_c();
        if (thermal_dead) {
          rescan |= heat != 0;
          heat = 0;
          say(0, "sensor suhu tidak terbaca, thermal_guard dimatikan");
        } else if (temp > 0) {
          int h = temp >= cfg.limit_c || (heat && temp >= cfg.limit_c - 1);
          if (h != heat) { heat = h; rescan = true; say(1, "suhu %d C, thermal %s", temp, h ? "AKTIF" : "normal"); }
        }
      }
      double delay, usage;
      sample_render(dt, &delay, &usage);
      // masuk di load_high+60, keluar di bawah load_high+30 supaya pin tidak bolak-balik
      bool over = load >= cfg.load_high + (overload ? 30 : 60);
      if (over != overload) { overload = over; rescan = true; }
      // profil dinilai dari EMA, bukan angka mentah satu interval
      smooth_usage = smooth_usage * 0.65 + usage * 0.35;
      if (heat) loading = false;  // thermal guard tidak menunggu profile_until
      if (t >= profile_until) {
        // render-bound masuk di 82%, keluar di bawah 68%
        bool bound = smooth_usage >= (render_bound ? 68 : 82);
        bool chunks = !heat && smooth_usage < 45 && load >= cfg.load_high;
        if (bound != render_bound || chunks != loading) {
          render_bound = bound;
          loading = chunks;
          profile_until = t + PROFILE_DWELL_S;
          rescan = true;
          say(1, "profil: %s (render %.0f%%)", bound ? "Max-FPS" : chunks ? "muat chunk" : "normal", smooth_usage);
        }
      }
      bool spike = cfg.spike_pct && delay >= cfg.spike_pct;
      if (spike || render_bound || load > cfg.load_low) busy = t;
      if (!engaged && (spike || render_bound || load >= cfg.load_high)) {
        engaged = rescan = true;
        busy = t;
        say(1, "AKTIF: CPU %.0f%%, antre %.0f%%, render %.0f%%", load, delay, smooth_usage);
      } else if (engaged && !spike && !render_bound && load <= cfg.load_low && (t - busy) * 1000 >= cfg.hold_ms) {
        restore_all();
        say(1, "LEPAS: CPU %.0f%%", load);
      }
      if (engaged && spike && cfg.freeze && t >= burst_ready) {
        burst_end = t + BURST_S;
        burst_ready = burst_end + BURST_GAP_S;
        rescan = true;
        say(2, "freeze worker berat: antre %.0f%%", delay);
      }
    }
    if (cfg.enabled && (rescan || t - scanned >= (engaged ? 1.0 : 5.0))) {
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
