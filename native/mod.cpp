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

static const char kSym[] =
    "_ZN2nn3hid18SendVibrationValueERKNS0_21VibrationDeviceHandleERKNS0_14VibrationValueE";

static int64_t now_ms() {
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

// ---------------------------------------------------------------- the hook
static uint32_t g_level[2];
static int64_t g_last_ms;
static int g_seen;

// Replaces hid_SendVibrationValue(const VibrationDeviceHandle&, const VibrationValue&).
// VibrationValue = {ampLow, freqLow, ampHigh, freqHigh}. Only stores; the worker thread does the JNI.
static void my_send(const void* handle, const void* value) {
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
    if (!__atomic_exchange_n(&g_seen, 1, __ATOMIC_RELAXED))
        LOGI("first vibration value: handle %u low %.2f high %.2f", h, (double)v[0], (double)v[2]);
}

// ---------------------------------------------------------------- worker: native -> Java
static JavaVM* g_vm;
static jclass g_cls;
static jmethodID g_set;

static void* worker(void*) {
    JNIEnv* env = nullptr;
    if (g_vm->AttachCurrentThread(&env, nullptr) != JNI_OK || !env) return nullptr;
    uint32_t sent[2] = {0, 0};
    int64_t last_send[2] = {0, 0};
    for (;;) {
        usleep(8000);
        int64_t now = now_ms();
        int64_t lc = __atomic_load_n(&g_last_ms, __ATOMIC_RELAXED);
        for (int h = 0; h < 2; h++) {
            uint32_t q = __atomic_load_n(&g_level[h], __ATOMIC_RELAXED);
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
static unsigned char g_buf[kChunk + 128] __attribute__((aligned(16)));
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

static int find_strings(const LibInfo& L, uintptr_t* out, int cap) {
    const size_t pl = sizeof(kSym);
    int found = 0;
    for (int s = 0; s < L.nseg; s++) {
        for (uintptr_t a = L.seg_lo[s]; a < L.seg_hi[s]; a += kChunk) {
            size_t want = L.seg_hi[s] - a;
            if (want > (size_t)kChunk) want = kChunk;
            ssize_t r = rd_mem(a, g_buf, want + pl - 1);
            if (r < (ssize_t)pl) continue;
            for (size_t i = 0; i + pl <= (size_t)r && i < want; i++) {
                if (g_buf[i] == (unsigned char)kSym[0] && memcmp(g_buf + i, kSym, pl) == 0 && found < cap)
                    out[found++] = a + i;
            }
        }
    }
    return found;
}

static bool heap_like(const Vma& v) {
    if (v.perms[0] != 'r' || v.perms[1] != 'w') return false;
    if (v.hi - v.lo > ((uintptr_t)512 << 20)) return false;
    uintptr_t self[3] = {(uintptr_t)g_buf, (uintptr_t)g_maps, (uintptr_t)g_v};
    for (int i = 0; i < 3; i++)
        if (self[i] >= v.lo && self[i] < v.hi) return false;  // never scan our own buffers
    if (!*v.name) return (v.hi - v.lo) <= ((uintptr_t)64 << 20);
    return !strcmp(v.name, "[heap]") || !strncmp(v.name, "[anon:scudo", 11) ||
           !strncmp(v.name, "[anon:libc_malloc", 17);
}

// Entry = {const char* mangled; void* ptr; bool is_data;} (24 bytes). Find every copy and point ptr at my_send.
static int scan_patch(int nv, uintptr_t lib_lo, uintptr_t lib_hi, const uintptr_t* strs, int ns, int* patched) {
    int total = 0;
    *patched = 0;
    const uint64_t mine = (uint64_t)(uintptr_t)&my_send;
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
                for (int k = 0; k < ns; k++) {
                    if (m != strs[k]) continue;
                    uint64_t p = *(const uint64_t*)(g_buf + off + 8);
                    if (g_buf[off + 16] != 0) continue;
                    if (!(p == mine || (p >= lib_lo && p < lib_hi))) continue;
                    total++;
                    if (p != mine) {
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
    g_mem = open("/proc/self/mem", O_RDWR | O_CLOEXEC);
    if (g_mem < 0) g_mem = open("/proc/self/mem", O_RDONLY | O_CLOEXEC);
    LibInfo L;
    uintptr_t strs[8];
    int ns = 0, tries = 0, stable = 0;
    int64_t t0 = now_ms(), t_found = 0;
    for (;;) {
        int64_t now = now_ms();
        if (!ns) {
            memset(&L, 0, sizeof L);
            dl_iterate_phdr(phdr_cb, &L);  // returns only after libdsr's static constructors have run
            if (!L.found) {
                if (now - t0 > 300000) return nullptr;
                usleep(10000);
                continue;
            }
            if (!t_found) t_found = now;
            ns = find_strings(L, strs, 8);
            if (!ns) {
                if (++tries > 20) {
                    LOGI("libdsr.so found but the SendVibrationValue name string is not in it; giving up");
                    return nullptr;
                }
                usleep(100000);
                continue;
            }
            LOGI("libdsr.so %lx-%lx, %d name string(s), +%lld ms after the module started",
                 (unsigned long)L.lo, (unsigned long)L.hi, ns, (long long)(now - t0));
        }
        int nv = read_maps();
        int pn = 0;
        int total = scan_patch(nv, L.lo, L.hi, strs, ns, &pn);
        if (pn) LOGI("patched %d registry slot(s) (%d entry copies seen)", pn, total);
        if (total > 0 && pn == 0) {
            if (++stable >= 3) {
                LOGI("registry hook in place");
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
