#include <jni.h>
#include <android/log.h>
#include <link.h>
#include <pthread.h>
#include <unistd.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <ctype.h>
#include <time.h>
#include "zygisk.hpp"
#include "dex_data.h"

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "rumblefix", __VA_ARGS__)

enum { S_HANDLES, S_INIT, S_INFO, S_SEND, S_ACTUAL, S_NP_FK, S_NP_HH, S_NP_JD, S_COUNT };
static const char* const kSym[S_COUNT] = {
    "_ZN2nn3hid25GetVibrationDeviceHandlesEPNS0_21VibrationDeviceHandleEiRKjNS_4util10BitFlagSetILi32ENS0_12NpadStyleTagEEE",
    "_ZN2nn3hid25InitializeVibrationDeviceERKNS0_21VibrationDeviceHandleE",
    "_ZN2nn3hid22GetVibrationDeviceInfoEPNS0_19VibrationDeviceInfoERKNS0_21VibrationDeviceHandleE",
    "_ZN2nn3hid18SendVibrationValueERKNS0_21VibrationDeviceHandleERKNS0_14VibrationValueE",
    "_ZN2nn3hid23GetActualVibrationValueEPNS0_14VibrationValueERKNS0_21VibrationDeviceHandleE",
    "_ZN2nn3hid12GetNpadStateEPNS0_16NpadFullKeyStateERKj",
    "_ZN2nn3hid12GetNpadStateEPNS0_17NpadHandheldStateERKj",
    "_ZN2nn3hid12GetNpadStateEPNS0_16NpadJoyDualStateERKj",
};
static void* g_orig[S_COUNT];
static void* g_mine[S_COUNT];
static int g_calls[S_COUNT];

static int64_t now_ms() {
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static bool first_calls(int s) { return __atomic_fetch_add(&g_calls[s], 1, __ATOMIC_RELAXED) < 3; }

// ---------------------------------------------------------------- hooks (all forward to the originals except SendVibrationValue)
static int w_handles(uint32_t* h, int count, const uint32_t* a, uint32_t b) {
    if (first_calls(S_HANDLES)) LOGI("GetVibrationDeviceHandles count=%d styleMask=0x%x", count, b);
    auto f = (int (*)(uint32_t*, int, const uint32_t*, uint32_t))__atomic_load_n(&g_orig[S_HANDLES], __ATOMIC_ACQUIRE);
    return f ? f(h, count, a, b) : 0;
}
static void w_init(const void* h) {
    if (first_calls(S_INIT)) LOGI("InitializeVibrationDevice handle %u", h ? *(const uint32_t*)h : 0xffffffffu);
    auto f = (void (*)(const void*))__atomic_load_n(&g_orig[S_INIT], __ATOMIC_ACQUIRE);
    if (f) f(h);
}
static void w_info(uint32_t* info, const void* h) {
    uint32_t hv = h ? *(const uint32_t*)h : 0;
    auto f = (void (*)(uint32_t*, const void*))__atomic_load_n(&g_orig[S_INFO], __ATOMIC_ACQUIRE);
    if (f) f(info, h);
    uint32_t was = info[1];
    info[1] = 1 + (hv & 1);  // VibrationDevicePosition: 1 = left, 2 = right (the port reports 0 = none)
    if (first_calls(S_INFO)) LOGI("GetVibrationDeviceInfo handle %u type %u position %u -> %u", hv, info[0], was, info[1]);
}
static void w_actual(float* v, const void* h) {
    if (first_calls(S_ACTUAL)) LOGI("GetActualVibrationValue handle %u", h ? *(const uint32_t*)h : 0xffffffffu);
    auto f = (void (*)(float*, const void*))__atomic_load_n(&g_orig[S_ACTUAL], __ATOMIC_ACQUIRE);
    if (f) f(v, h);
}

static uint32_t g_level[2];
static int64_t g_last_ms;
static int g_pos_seen;

// VibrationValue = {ampLow, freqLow, ampHigh, freqHigh}. Only stores; the worker thread does the JNI.
static void my_send(const void* handle, const void* value) {
    bool first = first_calls(S_SEND);
    if (!handle || !value) return;
    uint32_t h;
    float v[4];
    memcpy(&h, handle, sizeof h);
    memcpy(v, value, sizeof v);
    float a = v[0] > v[2] ? v[0] : v[2];
    if (!(a > 0.0f)) a = 0.0f;
    if (a > 1.0f) a = 1.0f;
    __atomic_store_n(&g_level[h & 1], (uint32_t)(a * 255.0f + 0.5f), __ATOMIC_RELAXED);
    __atomic_store_n(&g_last_ms, now_ms(), __ATOMIC_RELAXED);
    if (first || (a > 0.0f && !__atomic_exchange_n(&g_pos_seen, 1, __ATOMIC_RELAXED)))
        LOGI("SendVibrationValue handle %u amp low %.2f high %.2f", h, (double)v[0], (double)v[2]);
}

static void init_mine() {
    g_mine[S_HANDLES] = (void*)&w_handles;
    g_mine[S_INIT] = (void*)&w_init;
    g_mine[S_INFO] = (void*)&w_info;
    g_mine[S_SEND] = (void*)&my_send;
    g_mine[S_ACTUAL] = (void*)&w_actual;
}

// ---------------------------------------------------------------- worker: native -> Java
#include <math.h>
#include <stdlib.h>
#include "np_layout.h"
// Live tuning: /data/data/<pkg>/files/rumblefix.conf (written by the module's WebUI), re-read every second.
// Keys: enabled=0/1 (rumble)  strength=0..200 (% rumble)  ldz=0..50  rdz=0..50 (% stick deadzones)
//       swap=0/1 (rumble motors)  test=<number; a change fires a test buzz>
struct Cfg { int enabled; float strength, ldz, rdz; int swap; };
static Cfg g_cfg = {1, 1.0f, 0.0f, 0.0f, 0};
static int g_test_req;
static long g_test_seen = -1;
static int g_stick_max;
static void load_cfg() {
    FILE* f = fopen("/data/data/" PKG_MATCH "/files/rumblefix.conf", "r");
    if (!f) {
        if (g_test_seen < 0) g_test_seen = 0;  // no file yet: the first Test press must fire
        return;
    }
    Cfg c = {1, 1.0f, 0.0f, 0.0f, 0};
    long test = 0;
    char line[128];
    while (fgets(line, sizeof line, f)) {
        char k[32];
        float v;
        if (sscanf(line, " %31[a-z_] = %f", k, &v) != 2) continue;
        if (!strcmp(k, "enabled")) c.enabled = v > 0.5f;
        else if (!strcmp(k, "strength")) c.strength = v / 100.0f;
        else if (!strcmp(k, "ldz")) c.ldz = v / 100.0f;
        else if (!strcmp(k, "rdz")) c.rdz = v / 100.0f;
        else if (!strcmp(k, "swap")) c.swap = v > 0.5f;
        else if (!strcmp(k, "test")) test = (long)v;
    }
    fclose(f);
    if (c.strength < 0.0f) c.strength = 0.0f;
    if (c.strength > 2.0f) c.strength = 2.0f;
    if (c.ldz < 0.0f) c.ldz = 0.0f;
    if (c.ldz > 0.9f) c.ldz = 0.9f;
    if (c.rdz < 0.0f) c.rdz = 0.0f;
    if (c.rdz > 0.9f) c.rdz = 0.9f;
    if (g_test_seen < 0) g_test_seen = test;  // first read: remember it, do not buzz
    else if (test != g_test_seen) {
        g_test_seen = test;
        __atomic_store_n(&g_test_req, 1, __ATOMIC_RELAXED);
    }
    if (c.enabled != g_cfg.enabled || c.strength != g_cfg.strength || c.ldz != g_cfg.ldz || c.rdz != g_cfg.rdz ||
        c.swap != g_cfg.swap) {
        LOGI("config: rumble %d strength %.0f%% swap %d | stick deadzone L %.0f%% R %.0f%%", c.enabled,
             (double)(c.strength * 100.0f), c.swap, (double)(c.ldz * 100.0f), (double)(c.rdz * 100.0f));
        g_cfg = c;
    }
}
static uint32_t shape(uint32_t q) {
    if (!g_cfg.enabled) return 0;
    float o = ((float)q / 255.0f) * g_cfg.strength;
    if (o > 1.0f) o = 1.0f;
    return (uint32_t)(o * 255.0f + 0.5f);
}

// ---- stick deadzones: wrap the three GetNpadState functions and edit the sticks after the port fills them in ----
static void dz_stick(int32_t* x, int32_t* y, float dz) {
    if (dz <= 0.0f) return;
    float fx = (float)*x, fy = (float)*y;
    float r = sqrtf(fx * fx + fy * fy) / 32767.0f;
    if (r <= dz) {
        *x = 0;
        *y = 0;
        return;
    }
    float sc = (r - dz) / (1.0f - dz) / r;  // radial deadzone, rescaled so the edge is not a jump
    float nx = fx * sc, ny = fy * sc;
    if (nx > 32767.0f) nx = 32767.0f;
    if (nx < -32767.0f) nx = -32767.0f;
    if (ny > 32767.0f) ny = 32767.0f;
    if (ny < -32767.0f) ny = -32767.0f;
    *x = (int32_t)nx;
    *y = (int32_t)ny;
}
static void np_apply(void* out) {
    if (!out) return;
    char* b = (char*)out;
    int32_t* lx = (int32_t*)(b + NP_LX);
    int32_t* ly = (int32_t*)(b + NP_LY);
    int32_t* rx = (int32_t*)(b + NP_RX);
    int32_t* ry = (int32_t*)(b + NP_RY);
    int mx = abs(*lx);
    if (abs(*ly) > mx) mx = abs(*ly);
    if (abs(*rx) > mx) mx = abs(*rx);
    if (abs(*ry) > mx) mx = abs(*ry);
    if (mx > g_stick_max) g_stick_max = mx;
    dz_stick(lx, ly, g_cfg.ldz);
    dz_stick(rx, ry, g_cfg.rdz);
}
static void np_fk(void* out, const uint32_t* id) {
    auto f = (void (*)(void*, const uint32_t*))__atomic_load_n(&g_orig[S_NP_FK], __ATOMIC_ACQUIRE);
    if (f) f(out, id);
    np_apply(out);
}
static void np_hh(void* out, const uint32_t* id) {
    auto f = (void (*)(void*, const uint32_t*))__atomic_load_n(&g_orig[S_NP_HH], __ATOMIC_ACQUIRE);
    if (f) f(out, id);
    np_apply(out);
}
static void np_jd(void* out, const uint32_t* id) {
    auto f = (void (*)(void*, const uint32_t*))__atomic_load_n(&g_orig[S_NP_JD], __ATOMIC_ACQUIRE);
    if (f) f(out, id);
    np_apply(out);
}
static void init_np() {
    g_mine[S_NP_FK] = (void*)&np_fk;
    g_mine[S_NP_HH] = (void*)&np_hh;
    g_mine[S_NP_JD] = (void*)&np_jd;
}

static JavaVM* g_vm;
static jclass g_cls;
static jmethodID g_set;

static void* worker(void*) {
    JNIEnv* env = nullptr;
    if (g_vm->AttachCurrentThread(&env, nullptr) != JNI_OK || !env) return nullptr;
    uint32_t sent[2] = {0, 0};
    int64_t last_send[2] = {0, 0};
    int last_sum[S_COUNT] = {0};
    int last_sm = 0;
    int64_t last_log = 0;
    int64_t t_start = now_ms(), t_test = 0, last_cfg = -10000;
    int test = 0;
    for (;;) {
        usleep(8000);
        int64_t now = now_ms();
        if (__atomic_exchange_n(&g_test_req, 0, __ATOMIC_RELAXED) && test != 1) {
            test = 1;
            t_test = now;
            LOGI("test buzz");
            env->CallStaticVoidMethod(g_cls, g_set, (jint)0, (jint)200);
            env->CallStaticVoidMethod(g_cls, g_set, (jint)1, (jint)200);
        } else if (test == 1 && now - t_test > 600) {
            test = 0;
            env->CallStaticVoidMethod(g_cls, g_set, (jint)0, (jint)0);
            env->CallStaticVoidMethod(g_cls, g_set, (jint)1, (jint)0);
            sent[0] = sent[1] = 0;
            LOGI("test buzz done");
        }
        if (env->ExceptionCheck()) {
            env->ExceptionDescribe();
            env->ExceptionClear();
        }
        if (now - last_log > 5000) {
            last_log = now;
            int sm = __atomic_load_n(&g_stick_max, __ATOMIC_RELAXED);
            if (sm != last_sm) {
                last_sm = sm;
                LOGI("stick: largest raw value seen so far %d", sm);
            }
            int c[S_COUNT];
            bool diff = false;
            for (int k = 0; k < S_COUNT; k++) {
                c[k] = __atomic_load_n(&g_calls[k], __ATOMIC_RELAXED);
                if (c[k] != last_sum[k]) diff = true;
            }
            if (diff) {
                LOGI("calls so far: handles=%d init=%d info=%d send=%d actual=%d", c[0], c[1], c[2], c[3], c[4]);
                for (int k = 0; k < S_COUNT; k++) last_sum[k] = c[k];
            }
        }
        int64_t lc = __atomic_load_n(&g_last_ms, __ATOMIC_RELAXED);
        if (now - last_cfg > 1000) {
            last_cfg = now;
            load_cfg();
        }
        for (int h = 0; h < 2; h++) {
            uint32_t q = shape(__atomic_load_n(&g_level[g_cfg.swap ? 1 - h : h], __ATOMIC_RELAXED));
            if (lc == 0 || now - lc > 2500) q = 0;  // the game stopped sending: stop rumbling
            bool changed = q != sent[h];
            bool refresh = q > 0 && now - last_send[h] > 500;
            if (!changed && !refresh) continue;
            sent[h] = q;
            last_send[h] = now;
            env->CallStaticVoidMethod(g_cls, g_set, (jint)h, (jint)q);
            if (env->ExceptionCheck()) {
                env->ExceptionDescribe();
                env->ExceptionClear();
            }
        }
    }
    return nullptr;
}

// ---------------------------------------------------------------- finder: patch the HLE registry
struct Vma {
    uintptr_t lo, hi;
    char perms[5];
    const char* name;
};
enum { kMaxVma = 16384, kChunk = 1 << 20 };
static Vma g_v[kMaxVma];
static char g_maps[1 << 20];
static unsigned char g_buf[kChunk + 256] __attribute__((aligned(16)));
static uintptr_t g_sp[S_COUNT * 4];
static int g_sk[S_COUNT * 4];
static int g_nsp;
static int g_mem = -1;

static ssize_t rd_mem(uintptr_t a, void* dst, size_t n) {
    if (g_mem >= 0) return pread(g_mem, dst, n, (off_t)a);
    memcpy(dst, (const void*)a, n);
    return (ssize_t)n;
}

static const char* skip_fields(const char* s) {
    for (int f = 0; f < 5; f++) {
        while (*s && *s != ' ') s++;
        while (*s == ' ') s++;
    }
    return s;
}

static int read_maps() {
    int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    size_t n = 0;
    for (;;) {
        ssize_t r = read(fd, g_maps + n, sizeof(g_maps) - 1 - n);
        if (r <= 0) break;
        n += (size_t)r;
    }
    close(fd);
    g_maps[n] = 0;
    int c = 0;
    char* line = g_maps;
    while (*line && c < kMaxVma) {
        char* nl = strchr(line, '\n');
        if (nl) *nl = 0;
        unsigned long lo = 0, hi = 0;
        char perms[8] = {0};
        if (sscanf(line, "%lx-%lx %7s", &lo, &hi, perms) == 3) {
            Vma& v = g_v[c++];
            v.lo = lo;
            v.hi = hi;
            memcpy(v.perms, perms, 4);
            v.perms[4] = 0;
            v.name = skip_fields(line);
        }
        if (!nl) break;
        line = nl + 1;
    }
    return c;
}

struct LibInfo {
    bool found;
    uintptr_t lo, hi;
    int nseg;
    uintptr_t seg_lo[8], seg_hi[8];
};

static int phdr_cb(struct dl_phdr_info* info, size_t, void* data) {
    LibInfo* L = (LibInfo*)data;
    if (!info->dlpi_name || !strstr(info->dlpi_name, "libdsr.so")) return 0;
    L->found = true;
    L->lo = (uintptr_t)-1;
    L->hi = 0;
    L->nseg = 0;
    for (int i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr)& p = info->dlpi_phdr[i];
        if (p.p_type != PT_LOAD) continue;
        uintptr_t lo = info->dlpi_addr + p.p_vaddr, hi = lo + p.p_memsz;
        if (lo < L->lo) L->lo = lo;
        if (hi > L->hi) L->hi = hi;
        if ((p.p_flags & PF_R) && L->nseg < 8) {
            L->seg_lo[L->nseg] = lo;
            L->seg_hi[L->nseg] = lo + p.p_filesz;
            L->nseg++;
        }
    }
    return 1;
}

static void find_strings(const LibInfo& L) {
    size_t sl[S_COUNT];
    for (int k = 0; k < S_COUNT; k++) sl[k] = strlen(kSym[k]) + 1;
    g_nsp = 0;
    for (int s = 0; s < L.nseg; s++) {
        for (uintptr_t a = L.seg_lo[s]; a < L.seg_hi[s]; a += kChunk) {
            size_t want = L.seg_hi[s] - a;
            if (want > (size_t)kChunk) want = kChunk;
            ssize_t r = rd_mem(a, g_buf, want + 160);
            if (r <= 0) continue;
            for (size_t i = 0; i < want && i < (size_t)r; i++) {
                if (g_buf[i] != '_') continue;
                for (int k = 0; k < S_COUNT; k++) {
                    if (i + sl[k] <= (size_t)r && memcmp(g_buf + i, kSym[k], sl[k]) == 0 && g_nsp < S_COUNT * 4) {
                        g_sp[g_nsp] = a + i;
                        g_sk[g_nsp] = k;
                        g_nsp++;
                    }
                }
            }
        }
    }
}

static bool heap_like(const Vma& v) {
    if (v.perms[0] != 'r' || v.perms[1] != 'w') return false;
    if (v.hi - v.lo > ((uintptr_t)512 << 20)) return false;
    uintptr_t self[5] = {(uintptr_t)g_buf, (uintptr_t)g_maps, (uintptr_t)g_v, (uintptr_t)g_sp, (uintptr_t)g_orig};
    for (int i = 0; i < 5; i++)
        if (self[i] >= v.lo && self[i] < v.hi) return false;  // never scan our own data
    if (!*v.name) return (v.hi - v.lo) <= ((uintptr_t)64 << 20);
    return !strcmp(v.name, "[heap]") || !strncmp(v.name, "[anon:scudo", 11) ||
           !strncmp(v.name, "[anon:libc_malloc", 17);
}

// Entry = {const char* mangled; void* ptr; bool is_data;} (24 bytes). Find every copy, keep the original ptr, point ptr at my hook.
static int scan_patch(int nv, uintptr_t lib_lo, uintptr_t lib_hi, int* patched) {
    int total = 0;
    *patched = 0;
    for (int i = 0; i < nv; i++) {
        const Vma& v = g_v[i];
        if (!heap_like(v)) continue;
        for (uintptr_t a = v.lo; a < v.hi; a += kChunk) {
            size_t want = v.hi - a;
            if (want > (size_t)kChunk) want = kChunk;
            ssize_t r = rd_mem(a, g_buf, want + 24 > (v.hi - a) ? (v.hi - a) : want + 24);
            if (r < 24) continue;
            for (size_t off = 0; off + 24 <= (size_t)r && off < want; off += 8) {
                uint64_t m = *(const uint64_t*)(g_buf + off);
                if (m < lib_lo || m >= lib_hi) continue;
                for (int j = 0; j < g_nsp; j++) {
                    if (m != g_sp[j]) continue;
                    int k = g_sk[j];
                    uint64_t p = *(const uint64_t*)(g_buf + off + 8);
                    if (g_buf[off + 16] != 0) continue;
                    uint64_t mine = (uint64_t)(uintptr_t)g_mine[k];
                    if (!(p == mine || (p >= lib_lo && p < lib_hi))) continue;
                    total++;
                    if (p != mine) {
                        if (!__atomic_load_n(&g_orig[k], __ATOMIC_ACQUIRE))
                            __atomic_store_n(&g_orig[k], (void*)(uintptr_t)p, __ATOMIC_RELEASE);
                        *(volatile uint64_t*)(a + off + 8) = mine;
                        (*patched)++;
                    }
                }
            }
        }
    }
    return total;
}

static void* finder(void*) {
    init_mine();
    init_np();
    g_mem = open("/proc/self/mem", O_RDWR | O_CLOEXEC);
    if (g_mem < 0) g_mem = open("/proc/self/mem", O_RDONLY | O_CLOEXEC);
    LibInfo L;
    int tries = 0, stable = 0;
    bool have = false;
    int64_t t0 = now_ms(), t_found = 0;
    for (;;) {
        int64_t now = now_ms();
        if (!have) {
            memset(&L, 0, sizeof L);
            dl_iterate_phdr(phdr_cb, &L);  // returns only after libdsr's static constructors have run
            if (!L.found) {
                if (now - t0 > 300000) return nullptr;
                usleep(10000);
                continue;
            }
            if (!t_found) t_found = now;
            find_strings(L);
            if (!g_nsp) {
                if (++tries > 20) {
                    LOGI("libdsr.so found but no vibration name strings in it; giving up");
                    return nullptr;
                }
                usleep(100000);
                continue;
            }
            have = true;
            LOGI("libdsr.so %lx-%lx, %d name string(s), +%lld ms after the module started",
                 (unsigned long)L.lo, (unsigned long)L.hi, g_nsp, (long long)(now - t0));
        }
        int nv = read_maps();
        int pn = 0;
        int total = scan_patch(nv, L.lo, L.hi, &pn);
        if (pn) LOGI("patched %d registry slot(s) (%d entry copies seen)", pn, total);
        if (total > 0 && pn == 0) {
            if (++stable >= 3) {
                int have_orig = 0;
                for (int k = 0; k < S_COUNT; k++) have_orig += g_orig[k] != nullptr;
                LOGI("registry hook in place (%d of %d originals kept)", have_orig, S_COUNT);
                return nullptr;
            }
        } else {
            stable = 0;
        }
        if (total == 0 && now - t_found > 20000) {
            LOGI("no registry entry found in the heap; giving up");
            return nullptr;
        }
        usleep(25000);
    }
}

// ---------------------------------------------------------------- Zygisk module
static bool contains_ci(const char* hay, const char* needle) {
    size_t n = strlen(needle);
    for (; *hay; ++hay) {
        size_t i = 0;
        while (i < n && hay[i] && tolower((unsigned char)hay[i]) == tolower((unsigned char)needle[i])) ++i;
        if (i == n) return true;
    }
    return n == 0;
}

class RumbleFix : public zygisk::ModuleBase {
public:
    void onLoad(zygisk::Api* api, JNIEnv* env) override { api_ = api; env_ = env; }

    void preAppSpecialize(zygisk::AppSpecializeArgs* args) override {
        const char* n = args->nice_name ? env_->GetStringUTFChars(args->nice_name, nullptr) : nullptr;
        match_ = n && contains_ci(n, PKG_MATCH);
        if (n) env_->ReleaseStringUTFChars(args->nice_name, n);
        if (!match_) api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
    }

    void postAppSpecialize(const zygisk::AppSpecializeArgs*) override {
        if (!match_ || !inject()) return;
        pthread_t t;
        if (pthread_create(&t, nullptr, worker, nullptr) == 0) pthread_detach(t);
        if (pthread_create(&t, nullptr, finder, nullptr) == 0) pthread_detach(t);
        LOGI("injected, threads started");
    }

private:
    zygisk::Api* api_ = nullptr;
    JNIEnv* env_ = nullptr;
    bool match_ = false;

    bool fail(const char* what) {
        if (env_->ExceptionCheck()) env_->ExceptionClear();
        LOGI("failed: %s", what);
        return false;
    }

    bool inject() {
        JNIEnv* e = env_;
        if (e->GetJavaVM(&g_vm) != JNI_OK) return fail("GetJavaVM");
        jbyteArray arr = e->NewByteArray((jsize)kDexLen);
        if (!arr) return fail("NewByteArray");
        e->SetByteArrayRegion(arr, 0, (jsize)kDexLen, (const jbyte*)kDex);

        jclass bb = e->FindClass("java/nio/ByteBuffer");
        jmethodID wrap = bb ? e->GetStaticMethodID(bb, "wrap", "([B)Ljava/nio/ByteBuffer;") : nullptr;
        if (!wrap) return fail("ByteBuffer.wrap");
        jobject buf = e->CallStaticObjectMethod(bb, wrap, arr);

        jclass clc = e->FindClass("java/lang/ClassLoader");
        jmethodID gsc = clc ? e->GetStaticMethodID(clc, "getSystemClassLoader", "()Ljava/lang/ClassLoader;") : nullptr;
        if (!gsc) return fail("getSystemClassLoader");
        jobject parent = e->CallStaticObjectMethod(clc, gsc);

        jclass imc = e->FindClass("dalvik/system/InMemoryDexClassLoader");
        jmethodID ctor = imc ? e->GetMethodID(imc, "<init>", "(Ljava/nio/ByteBuffer;Ljava/lang/ClassLoader;)V") : nullptr;
        if (!ctor) return fail("InMemoryDexClassLoader");
        jobject loader = e->NewObject(imc, ctor, buf, parent);
        if (!loader) return fail("new loader");

        jmethodID lc = e->GetMethodID(clc, "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;");
        jstring nm = e->NewStringUTF("rumblefix.Rumble");
        jclass cls = (jclass)e->CallObjectMethod(loader, lc, nm);
        if (!cls || e->ExceptionCheck()) return fail("loadClass");
        g_set = e->GetStaticMethodID(cls, "set", "(II)V");
        if (!g_set) return fail("Rumble.set");
        g_cls = (jclass)e->NewGlobalRef(cls);
        return true;
    }
};

REGISTER_ZYGISK_MODULE(RumbleFix)
