// ResScale - atur resolusi render Minecraft Bedrock (Android ARM64), 10% - 100%
//
// Cara kerja: hook eglCreateWindowSurface lewat patch GOT, lalu pakai
// ANativeWindow_setBuffersGeometry supaya buffer render lebih kecil dari layar.
// Android meng-upscale hasilnya ke layar secara otomatis.
//
// Tidak butuh offset internal Minecraft, jadi tidak tergantung versi game.
//
// Slider "Resolution Scale" (10-100%) muncul di Mod Menu LeviLauncher.
// Nilai terakhir disimpan di:
//   /storage/emulated/0/Android/data/<package>/files/resscale.txt
// dan dibaca lagi saat game dimulai.
//
// WAJIB dibuild dengan SDK preloader-android (header <pl/...>) yang versinya
// sama dengan LeviLauncher yang terpasang. Lihat catatan di balasan.

#include <pl/Mod.hpp>
#include <pl/ModMenu.hpp>

#include <EGL/egl.h>
#include <android/log.h>
#include <android/native_window.h>
#include <dlfcn.h>
#include <elf.h>
#include <link.h>
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <set>
#include <string>
#include <string_view>

#define TAG "ResScale"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

static constexpr int MIN_PERCENT = 10;
static constexpr int MAX_PERCENT = 100;

using CreateSurfaceFn = EGLSurface (*)(EGLDisplay, EGLConfig,
                                       EGLNativeWindowType, const EGLint*);

static CreateSurfaceFn g_orig = nullptr;
static std::atomic<int> g_percent{100};  // nilai efektif yang dipakai
static std::atomic<int> g_user{100};     // nilai slider
static std::atomic<bool> g_on{true};     // modul aktif / tidak
static std::set<uintptr_t> g_patched;  // base address lib yang sudah dipatch
static std::mutex g_mutex;

// Window yang sedang dipakai game (untuk ubah skala saat game berjalan)
static ANativeWindow* g_window = nullptr;
static int g_nativeW = 0, g_nativeH = 0;
static std::mutex g_winMutex;

// ----------------------------------------------------------- skala

static void applyScale() {
    std::lock_guard<std::mutex> lk(g_winMutex);
    if (!g_window || g_nativeW <= 0 || g_nativeH <= 0) return;
    int p = g_percent.load();
    int nw = std::max(1, g_nativeW * p / 100);
    int nh = std::max(1, g_nativeH * p / 100);
    int r = ANativeWindow_setBuffersGeometry(g_window, nw, nh, 0);
    LOGI("%dx%d -> %dx%d (%d%%, hasil %d)", g_nativeW, g_nativeH, nw, nh, p, r);
}

// Bisa dipanggil dari slider Mod Menu.
extern "C" __attribute__((visibility("default"))) void resscale_set_percent(
    int percent) {
    percent = std::clamp(percent, MIN_PERCENT, MAX_PERCENT);
    if (percent == g_percent.load()) return;
    g_percent.store(percent);
    // Sengaja tidak memanggil applyScale() di sini: kalau ukuran buffer diubah
    // saat game jalan, game tidak tahu dan tetap menggambar dengan ukuran lama,
    // sehingga tampilan terlihat ter-zoom. Skala baru dipakai saat surface
    // dibuat (restart game), karena saat itu game membaca ukuran yang benar.
}

// ---------------------------------------------------------------- config

static std::string configPath() {
    FILE* f = fopen("/proc/self/cmdline", "r");
    if (!f) return {};
    char buf[256] = {0};
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = 0;
    if (!buf[0]) return {};
    return std::string("/storage/emulated/0/Android/data/") + buf +
           "/files/resscale.txt";
}

// Return -1 kalau file tidak ada / tidak valid
static int readPercentFile(const std::string& path) {
    if (path.empty()) return -1;
    FILE* f = fopen(path.c_str(), "r");
    if (!f) return -1;
    float v = 0;
    int ok = fscanf(f, "%f", &v);
    fclose(f);
    if (ok != 1) return -1;
    return std::clamp((int)(v + 0.5f), MIN_PERCENT, MAX_PERCENT);
}

static void savePercent(int v) {
    std::string path = configPath();
    if (path.empty()) return;
    FILE* f = fopen(path.c_str(), "w");
    if (!f) {
        LOGE("gagal menyimpan %s", path.c_str());
        return;
    }
    fprintf(f, "%d\n", v);
    fclose(f);
}

static void refreshScale() {
    resscale_set_percent(g_on.load() ? g_user.load() : 100);
}

// ------------------------------------------------------------------ hook

static EGLSurface my_eglCreateWindowSurface(EGLDisplay dpy, EGLConfig cfg,
                                            EGLNativeWindowType win,
                                            const EGLint* attribs) {
    if (win) {
        // Reset ke ukuran asli window dulu, supaya tidak menumpuk
        // kalau surface dibuat ulang.
        ANativeWindow_setBuffersGeometry(win, 0, 0, 0);
        int w = ANativeWindow_getWidth(win);
        int h = ANativeWindow_getHeight(win);
        if (w > 0 && h > 0) {
            {
                std::lock_guard<std::mutex> lk(g_winMutex);
                if (g_window != win) {
                    ANativeWindow_acquire(win);
                    if (g_window) ANativeWindow_release(g_window);
                    g_window = win;
                }
                g_nativeW = w;
                g_nativeH = h;
            }
            applyScale();
        }
    }
    return g_orig(dpy, cfg, win, attribs);
}
// ------------------------------------------------------------- GOT patch

static bool patchSlot(void** slot) {
    long pg = sysconf(_SC_PAGESIZE);
    uintptr_t page = (uintptr_t)slot & ~(uintptr_t)(pg - 1);
    if (mprotect((void*)page, pg, PROT_READ | PROT_WRITE) != 0) return false;
    *slot = (void*)my_eglCreateWindowSurface;
    __builtin___clear_cache((char*)page, (char*)page + pg);
    return true;
}

static int patchRelocs(ElfW(Addr) base, const ElfW(Rela) * rel, size_t bytes,
                       const ElfW(Sym) * symtab, const char* strtab) {
    int count = 0;
    size_t n = bytes / sizeof(ElfW(Rela));
    for (size_t i = 0; i < n; i++) {
        uint32_t type = ELF64_R_TYPE(rel[i].r_info);
        // JUMP_SLOT=1026, GLOB_DAT=1025, ABS64=257 (aarch64)
        if (type != 1026 && type != 1025 && type != 257) continue;
        uint32_t sym = ELF64_R_SYM(rel[i].r_info);
        if (sym == 0) continue;
        const char* name = strtab + symtab[sym].st_name;
        if (strcmp(name, "eglCreateWindowSurface") != 0) continue;
        void** slot = (void**)(base + rel[i].r_offset);
        if (patchSlot(slot)) count++;
    }
    return count;
}

static int patchLib(const dl_phdr_info* info) {
    ElfW(Addr) base = info->dlpi_addr;
    const ElfW(Dyn)* dyn = nullptr;
    for (int i = 0; i < info->dlpi_phnum; i++) {
        if (info->dlpi_phdr[i].p_type == PT_DYNAMIC) {
            dyn = (const ElfW(Dyn)*)(base + info->dlpi_phdr[i].p_vaddr);
            break;
        }
    }
    if (!dyn) return 0;

    auto fix = [&](ElfW(Addr) v) -> ElfW(Addr) {
        return v >= base ? v : base + v;  // beda versi linker: sudah/belum relokasi
    };

    const ElfW(Sym)* symtab = nullptr;
    const char* strtab = nullptr;
    const ElfW(Rela)* jmprel = nullptr;
    const ElfW(Rela)* rela = nullptr;
    size_t pltsz = 0, relasz = 0;

    for (const ElfW(Dyn)* d = dyn; d->d_tag != DT_NULL; d++) {
        switch (d->d_tag) {
            case DT_SYMTAB: symtab = (const ElfW(Sym)*)fix(d->d_un.d_ptr); break;
            case DT_STRTAB: strtab = (const char*)fix(d->d_un.d_ptr); break;
            case DT_JMPREL: jmprel = (const ElfW(Rela)*)fix(d->d_un.d_ptr); break;
            case DT_PLTRELSZ: pltsz = d->d_un.d_val; break;
            case DT_RELA: rela = (const ElfW(Rela)*)fix(d->d_un.d_ptr); break;
            case DT_RELASZ: relasz = d->d_un.d_val; break;
        }
    }
    if (!symtab || !strtab) return 0;

    int c = 0;
    if (jmprel && pltsz) c += patchRelocs(base, jmprel, pltsz, symtab, strtab);
    if (rela && relasz) c += patchRelocs(base, rela, relasz, symtab, strtab);
    return c;
}

static bool isSystemLib(const char* name) {
    if (!name || !*name) return true;
    static const char* skip[] = {"/system", "/apex", "/vendor", "/system_ext",
                                 "/product", "/odm"};
    for (auto p : skip)
        if (strncmp(name, p, strlen(p)) == 0) return true;
    return strstr(name, "libresscale") != nullptr;  // jangan patch diri sendiri
}

static int scanAndPatch() {
    int total = 0;
    dl_iterate_phdr(
        [](dl_phdr_info* info, size_t, void* data) -> int {
            if (isSystemLib(info->dlpi_name)) return 0;
            std::lock_guard<std::mutex> lk(g_mutex);
            if (g_patched.count(info->dlpi_addr)) return 0;
            int c = patchLib(info);
            if (c > 0) {
                g_patched.insert(info->dlpi_addr);
                *(int*)data += c;
                LOGI("dipatch %d slot di %s", c, info->dlpi_name);
            }
            return 0;
        },
        &total);
    return total;
}

// Jalan di thread terpisah: library game mungkin belum dimuat saat mod ini
// dimuat, dan kerja berat bisa memicu ANR.
static void* workerThread(void*) {
    g_orig = (CreateSurfaceFn)dlsym(RTLD_DEFAULT, "eglCreateWindowSurface");
    if (!g_orig) {
        LOGE("eglCreateWindowSurface tidak ditemukan");
        return nullptr;
    }
    // Poll sampai ~20 detik; scanAndPatch idempotent.
    for (int i = 0; i < 4000; i++) {
        scanAndPatch();
        usleep(5000);
    }
    LOGI("selesai polling, total lib dipatch: %zu", g_patched.size());
    return nullptr;
}

static void startWorker() {
    static std::atomic<bool> started{false};
    if (started.exchange(true)) return;

    int v = readPercentFile(configPath());
    if (v > 0) {
        g_user.store(v);
        g_percent.store(v);
    }
    pthread_t t;
    if (pthread_create(&t, nullptr, workerThread, nullptr) == 0) {
        pthread_detach(t);
    }
}

// ---------------------------------------------------------- Mod Menu

namespace {
constexpr const char* ModuleId = "resscale.main";
}

class ResScaleMod {
public:
    static ResScaleMod& instance() {
        static ResScaleMod inst;
        return inst;
    }

    ResScaleMod() : mSelf(*ll::mod::NativeMod::current()) {}

    [[nodiscard]] ll::mod::NativeMod& getSelf() const { return mSelf; }

    bool load() { return true; }

    bool enable() {
        startWorker();
        g_on.store(true);
        return pl::modmenu::ModuleBuilder(ModuleId, "Resolution Scale")
            .modId(getSelf().getId())
            .description("Atur resolusi render 10% - 100%. Berlaku setelah game ditutup lalu dibuka lagi.")
            .defaultEnabled(true)
            .onToggle([](std::string_view, bool enabled) {
                g_on.store(enabled);
                refreshScale();
            })
            .onConfigChanged([](std::string_view, std::string_view key, auto value) {
                if (key != "percent") return;
                std::string s(value);
                int v = std::clamp((int)(strtof(s.c_str(), nullptr) + 0.5f),
                                   MIN_PERCENT, MAX_PERCENT);
                g_user.store(v);
                savePercent(v);
                refreshScale();
            })
            .config("percent", "Resolution (%)",
                    pl::modmenu::ConfigType::SliderInt,
                    std::to_string(g_user.load()), "10", "100")
            .registerModule();
    }

    bool disable() {
        pl::modmenu::unregisterModule(ModuleId);
        g_on.store(false);
        refreshScale();  // kembalikan ke 100%
        return true;
    }

    bool unload() { return true; }

private:
    ll::mod::NativeMod& mSelf;
};

PL_REGISTER_MOD(ResScaleMod, ResScaleMod::instance())
