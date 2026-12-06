// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Gio470
// Shader Stutter Fix: Zygisk module for Minecraft Bedrock (Android, OpenGL ES).
// Loaded only into com.mojang.minecraftpe (unloaded from every other process).
//
// Minecraft with Vibrant Visuals repeatedly deletes and rebuilds the same shader
// programs, freezing the render thread for 1-3 s each time. This module:
//   * caches linked program binaries (glGetProgramBinary) keyed by shader sources,
//     attribute bindings and program parameters, and loads them with
//     glProgramBinary instead of relinking;
//   * skips glCompileShader for sources that compiled OK before, reporting them as
//     compiled; such shaders are compiled for real only if a program using them
//     has to be linked normally (cache miss or failed binary load);
//   * saves the cache to Minecraft's cache dir so it survives restarts. The file
//     is discarded when the GPU driver or the Minecraft install changes.
//
// System properties (read when Minecraft starts):
//   debug.shaderstutterfix.mode   (unset) full | off | noskip | nodisk | clear
//   debug.shaderstutterfix.stats  1 = log FPS and frame spikes to logcat
// Log tag: ShaderStutterFix

#include <GLES3/gl3.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <android/log.h>
#include <dlfcn.h>
#include <sys/system_properties.h>
#include <unistd.h>
#include <time.h>
#include <sys/mman.h>
#include <cerrno>

#include "zygisk.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#define TAG "ShaderStutterFix"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, TAG, __VA_ARGS__)

// ---------------------------------------------------------------- minimal arm64 inline hooker
//
// Two cases, both checked instruction by instruction before patching:
//  * Android GL entry stubs (mrs x16,tpidr_el0; ldr; cbz +12; ldr; br x16; ret):
//    the whole 24-byte stub is position independent, so the trampoline is an
//    exact copy and never jumps back.
//  * Other functions: the first 4 instructions are copied if none is PC-relative
//    or a branch, followed by a jump back to func+16.
// The target's first 16 bytes become: ldr x17, #8; br x17; .quad replacement.
// (The system GL/EGL libraries carry no BTI notes, so no landing pads are needed.)

static uint8_t *g_tramp = nullptr;
static size_t g_trampUsed = 0;
static bool g_trampRWX = false;
static const size_t kTrampSize = 16384;

static uint32_t *alloc_tramp(size_t bytes) {
    if (!g_tramp) {
        void *p = mmap(nullptr, kTrampSize, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p != MAP_FAILED) {
            g_trampRWX = true;
        } else {
            p = mmap(nullptr, kTrampSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (p == MAP_FAILED) { LOGW("trampoline mmap failed: %s", strerror(errno)); return nullptr; }
        }
        g_tramp = (uint8_t *) p;
    }
    bytes = (bytes + 15) & ~(size_t) 15;
    if (g_trampUsed + bytes > kTrampSize) return nullptr;
    uint32_t *r = (uint32_t *) (g_tramp + g_trampUsed);
    g_trampUsed += bytes;
    return r;
}

// Make trampolines executable if they could not be mapped RWX up front.
static bool finalize_tramps() {
    if (!g_tramp || g_trampRWX) return true;
    if (mprotect(g_tramp, kTrampSize, PROT_READ | PROT_EXEC) != 0) {
        LOGW("trampoline mprotect failed: %s", strerror(errno));
        return false;
    }
    __builtin___clear_cache((char *) g_tramp, (char *) g_tramp + g_trampUsed);
    return true;
}

static bool is_pc_relative_or_branch(uint32_t i) {
    return (i & 0x7c000000) == 0x14000000 ||   // B, BL
           (i & 0xff000010) == 0x54000000 ||   // B.cond
           (i & 0x7e000000) == 0x34000000 ||   // CBZ, CBNZ
           (i & 0x7e000000) == 0x36000000 ||   // TBZ, TBNZ
           (i & 0x1f000000) == 0x10000000 ||   // ADR, ADRP
           (i & 0x3b000000) == 0x18000000 ||   // LDR (literal)
           (i & 0xfffffc1f) == 0xd65f0000 ||   // RET
           (i & 0xfffffc1f) == 0xd61f0000;     // BR
}

static bool is_gl_stub(const uint32_t *c) {
    return c[0] == 0xd53bd050 &&                  // mrs x16, tpidr_el0
           (c[1] & 0xffc003ff) == 0xf9400210 &&   // ldr x16, [x16, #imm]
           c[2] == 0xb4000070 &&                  // cbz x16, +12
           (c[3] & 0xffc003ff) == 0xf9400210 &&   // ldr x16, [x16, #imm]
           c[4] == 0xd61f0200 &&                  // br x16
           c[5] == 0xd65f03c0;                    // ret
}

static bool write_code(void *addr, const void *src, size_t n) {
    uintptr_t pg = (uintptr_t) sysconf(_SC_PAGESIZE);
    uintptr_t start = (uintptr_t) addr & ~(pg - 1);
    uintptr_t end = ((uintptr_t) addr + n + pg - 1) & ~(pg - 1);
    if (mprotect((void *) start, end - start, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
        LOGW("mprotect RWX on %p failed: %s", addr, strerror(errno));
        return false;
    }
    memcpy(addr, src, n);
    __builtin___clear_cache((char *) addr, (char *) addr + n);
    mprotect((void *) start, end - start, PROT_READ | PROT_EXEC);
    return true;
}

static int inline_hook(void *func, void *replace, void **backup) {
    const uint32_t *c = (const uint32_t *) func;
    uint32_t *t;
    if (is_gl_stub(c)) {
        t = alloc_tramp(24);
        if (!t) return -1;
        memcpy(t, c, 24);
    } else {
        for (int i = 0; i < 4; i++) {
            if (is_pc_relative_or_branch(c[i])) {
                LOGW("cannot relocate %p: insn %d = %08x", func, i, c[i]);
                return -1;
            }
        }
        t = alloc_tramp(32);
        if (!t) return -1;
        memcpy(t, c, 16);
        t[4] = 0x58000051;   // ldr x17, #8
        t[5] = 0xd61f0220;   // br x17
        uint64_t back = (uint64_t) (c + 4);
        memcpy(t + 6, &back, 8);
    }
    if (g_trampRWX) __builtin___clear_cache((char *) t, (char *) (t + 8));

    uint32_t patch[4] = {0x58000051, 0xd61f0220, 0, 0};
    uint64_t dst = (uint64_t) replace;
    memcpy(patch + 2, &dst, 8);
    if (!write_code(func, patch, sizeof patch)) return -1;
    *backup = t;
    return 0;
}

typedef int (*HookFunType)(void *func, void *replace, void **backup);
static HookFunType g_hook = inline_hook;

// ---------------------------------------------------------------- config

static const char *kPackage = "com.mojang.minecraftpe";
static const char *kCacheFile = "/data/data/com.mojang.minecraftpe/cache/shaderstutterfix.bin";
static const uint32_t kFileVersion = 1;

static bool g_cacheOn = true;
static bool g_skipOn = true;
static bool g_diskOn = true;

// ---------------------------------------------------------------- helpers

static double now_ms() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

struct Hasher {
    uint64_t a = 1469598103934665603ULL;   // FNV-1a 64
    uint64_t b = 0x9E3779B97F4A7C15ULL;    // second, independent mix
    uint64_t n = 0;
    void add(const char *s, size_t len) {
        for (size_t i = 0; i < len; i++) {
            uint8_t c = (uint8_t) s[i];
            a ^= c; a *= 1099511628211ULL;
            b ^= c; b *= 0xFF51AFD7ED558CCDULL; b ^= b >> 29;
        }
        n += len;
    }
    std::string str() const {
        char buf[64];
        snprintf(buf, sizeof buf, "%016llx%016llx-%llx", (unsigned long long) a,
                 (unsigned long long) b, (unsigned long long) n);
        return buf;
    }
};

// ---------------------------------------------------------------- GL function pointers

typedef void (*PFN_ShaderSource)(GLuint, GLsizei, const GLchar *const *, const GLint *);
typedef void (*PFN_U)(GLuint);
typedef void (*PFN_UU)(GLuint, GLuint);
typedef void (*PFN_BindAttrib)(GLuint, GLuint, const GLchar *);
typedef void (*PFN_ProgParam)(GLuint, GLenum, GLint);
typedef void (*PFN_TFV)(GLuint, GLsizei, const GLchar *const *, GLenum);
typedef void (*PFN_GetShaderiv)(GLuint, GLenum, GLint *);
typedef void (*PFN_GetShaderInfoLog)(GLuint, GLsizei, GLsizei *, GLchar *);
typedef void (*PFN_GetProgramiv)(GLuint, GLenum, GLint *);
typedef void (*PFN_GetProgramBinary)(GLuint, GLsizei, GLsizei *, GLenum *, void *);
typedef void (*PFN_ProgramBinary)(GLuint, GLenum, const void *, GLsizei);
typedef GLenum (*PFN_GetError)();
typedef const GLubyte *(*PFN_GetString)(GLenum);
typedef EGLBoolean (*PFN_Swap)(EGLDisplay, EGLSurface);
typedef EGLBoolean (*PFN_SwapDamage)(EGLDisplay, EGLSurface, EGLint *, EGLint);

// Unhooked functions we call ourselves.
static PFN_GetProgramiv p_GetProgramiv;
static PFN_GetProgramBinary p_GetProgramBinary;
static PFN_ProgramBinary p_ProgramBinary;
static PFN_GetError p_GetError;
static PFN_GetString p_GetString;
// Real (pre-hook) versions of hooked functions, for our own calls.
static PFN_U r_CompileShader;
static PFN_GetShaderiv r_GetShaderiv;
static PFN_ProgParam r_ProgramParameteri;

// ---------------------------------------------------------------- state

struct Binary { GLenum format; std::vector<uint8_t> data; };

static std::mutex g_mu;
static std::unordered_map<GLuint, std::string> g_shaderHash;
static std::unordered_map<GLuint, std::vector<GLuint>> g_progShaders;
static std::unordered_map<GLuint, std::vector<std::string>> g_progExtra;
static std::unordered_set<GLuint> g_progNoCache;
static std::unordered_set<GLuint> g_deferred;
static std::unordered_map<std::string, Binary> g_cache;
static std::unordered_set<std::string> g_goodSources;

struct Stats {
    uint64_t links = 0, hits = 0, misses = 0, loadFails = 0, saveFails = 0;
    uint64_t compiles = 0, skipped = 0, late = 0, compileFails = 0;
    double linkMs = 0, compileMs = 0;
};
static Stats g_st;

// Per-frame counters (render thread).
static std::atomic<int> f_links{0}, f_hits{0}, f_misses{0}, f_compiles{0}, f_skipped{0}, f_late{0};
static std::atomic<int> f_linkMs{0}, f_compileMs{0};

// ---------------------------------------------------------------- disk cache

static std::mutex g_qmu;
static std::condition_variable g_qcv;
static std::deque<std::vector<uint8_t>> g_queue;
static bool g_writerStarted = false;

static void put_u32(std::vector<uint8_t> &v, uint32_t x) {
    for (int i = 0; i < 4; i++) v.push_back((uint8_t) (x >> (8 * i)));
}
static void put_str(std::vector<uint8_t> &v, const std::string &s) {
    put_u32(v, (uint32_t) s.size());
    v.insert(v.end(), s.begin(), s.end());
}

static void enqueue(std::vector<uint8_t> rec) {
    if (!g_diskOn) return;
    {
        std::lock_guard<std::mutex> l(g_qmu);
        g_queue.push_back(std::move(rec));
    }
    g_qcv.notify_one();
}

static void writer_loop() {
    for (;;) {
        std::vector<uint8_t> rec;
        {
            std::unique_lock<std::mutex> l(g_qmu);
            g_qcv.wait(l, [] { return !g_queue.empty(); });
            rec = std::move(g_queue.front());
            g_queue.pop_front();
        }
        FILE *f = fopen(kCacheFile, "ab");
        if (!f) continue;
        fwrite(rec.data(), 1, rec.size(), f);
        // Batch whatever else is queued into the same open.
        for (;;) {
            std::vector<uint8_t> more;
            {
                std::lock_guard<std::mutex> l(g_qmu);
                if (g_queue.empty()) break;
                more = std::move(g_queue.front());
                g_queue.pop_front();
            }
            fwrite(more.data(), 1, more.size(), f);
        }
        fclose(f);
    }
}

static void rec_program(const std::string &key, const Binary &b) {
    std::vector<uint8_t> r;
    r.push_back(1);
    put_str(r, key);
    put_u32(r, b.format);
    put_u32(r, (uint32_t) b.data.size());
    r.insert(r.end(), b.data.begin(), b.data.end());
    enqueue(std::move(r));
}
static void rec_simple(uint8_t type, const std::string &key) {
    std::vector<uint8_t> r;
    r.push_back(type);
    put_str(r, key);
    enqueue(std::move(r));
}

static bool rd_u32(FILE *f, uint32_t &x) {
    uint8_t b[4];
    if (fread(b, 1, 4, f) != 4) return false;
    x = b[0] | (b[1] << 8) | (b[2] << 16) | ((uint32_t) b[3] << 24);
    return true;
}
static bool rd_str(FILE *f, std::string &s, uint32_t max) {
    uint32_t n;
    if (!rd_u32(f, n) || n > max) return false;
    s.resize(n);
    return n == 0 || fread(&s[0], 1, n, f) == n;
}

static void write_header(const std::string &fp) {
    FILE *f = fopen(kCacheFile, "wb");
    if (!f) { LOGW("cannot create %s", kCacheFile); return; }
    std::vector<uint8_t> h = {'M', 'C', 'S', 'C'};
    put_u32(h, kFileVersion);
    put_str(h, fp);
    fwrite(h.data(), 1, h.size(), f);
    fclose(f);
}

// Rewrites the file from memory (used after a corrupt tail).
static void rewrite_file(const std::string &fp) {
    write_header(fp);
    for (auto &s : g_goodSources) rec_simple(2, s);
    for (auto &kv : g_cache) rec_program(kv.first, kv.second);
}

static std::string game_install_path() {
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) return "?";
    char line[1024];
    std::string out = "?";
    while (fgets(line, sizeof line, f)) {
        char *p = strstr(line, "libminecraftpe.so");
        if (!p) continue;
        char *path = strchr(line, '/');
        if (path) {
            out.assign(path, p - path);
            break;
        }
    }
    fclose(f);
    return out;
}

static void load_disk_cache(const std::string &fp) {
    FILE *f = fopen(kCacheFile, "rb");
    if (!f) { write_header(fp); LOGI("no cache file yet, created"); return; }
    char magic[4];
    uint32_t ver = 0;
    std::string ffp;
    bool ok = fread(magic, 1, 4, f) == 4 && memcmp(magic, "MCSC", 4) == 0 &&
              rd_u32(f, ver) && ver == kFileVersion && rd_str(f, ffp, 4096) && ffp == fp;
    if (!ok) {
        fclose(f);
        write_header(fp);
        LOGI("cache file was for another driver/game install, started fresh");
        return;
    }
    size_t progs = 0, srcs = 0, tomb = 0;
    bool corrupt = false;
    for (;;) {
        int type = fgetc(f);
        if (type == EOF) break;
        std::string key;
        if (!rd_str(f, key, 65536)) { corrupt = true; break; }
        if (type == 1) {
            uint32_t fmt, len;
            if (!rd_u32(f, fmt) || !rd_u32(f, len) || len > (64u << 20)) { corrupt = true; break; }
            Binary b{fmt, std::vector<uint8_t>(len)};
            if (len && fread(b.data.data(), 1, len, f) != len) { corrupt = true; break; }
            g_cache[key] = std::move(b);
            progs++;
        } else if (type == 2) {
            g_goodSources.insert(key);
            srcs++;
        } else if (type == 3) {
            g_cache.erase(key);
            tomb++;
        } else { corrupt = true; break; }
    }
    fclose(f);
    LOGI("loaded cache: %zu program records, %zu good sources, %zu removed%s -> %zu programs",
         progs, srcs, tomb, corrupt ? " (corrupt tail, rewriting)" : "", g_cache.size());
    if (corrupt) rewrite_file(fp);
}

static std::once_flag g_initOnce;

// Runs on the GL thread at the first shader call (needs a current context).
static void ensure_init() {
    std::call_once(g_initOnce, [] {
        if (!g_diskOn) { LOGI("disk cache disabled"); return; }
        const char *ren = p_GetString ? (const char *) p_GetString(GL_RENDERER) : nullptr;
        const char *ver = p_GetString ? (const char *) p_GetString(GL_VERSION) : nullptr;
        std::string fp = std::string(ren ? ren : "?") + "|" + (ver ? ver : "?") + "|" + game_install_path();
        LOGI("fingerprint: %s", fp.c_str());
        {
            std::lock_guard<std::mutex> l(g_mu);
            load_disk_cache(fp);
        }
        if (!g_writerStarted) {
            g_writerStarted = true;
            std::thread(writer_loop).detach();
        }
    });
}

// ---------------------------------------------------------------- core logic

static void drain_errors() {
    for (int i = 0; i < 8 && p_GetError() != GL_NO_ERROR; i++) {}
}

static bool cache_ready() {
    return g_cacheOn && p_GetProgramiv && p_GetProgramBinary && p_ProgramBinary && p_GetError &&
           r_ProgramParameteri;
}

// Caller holds g_mu.
static bool program_key(GLuint prog, std::string &out) {
    if (g_progNoCache.count(prog)) return false;
    auto it = g_progShaders.find(prog);
    if (it == g_progShaders.end() || it->second.empty()) return false;
    std::vector<std::string> parts;
    for (GLuint s : it->second) {
        auto h = g_shaderHash.find(s);
        if (h == g_shaderHash.end()) return false;
        parts.push_back(h->second);
    }
    std::sort(parts.begin(), parts.end());
    std::vector<std::string> extra;
    auto e = g_progExtra.find(prog);
    if (e != g_progExtra.end()) extra = e->second;
    std::sort(extra.begin(), extra.end());
    out.clear();
    for (auto &p : parts) { out += p; out += '+'; }
    out += '|';
    for (auto &x : extra) { out += x; out += ','; }
    return true;
}

static void on_shader_source(GLuint id, GLsizei count, const GLchar *const *strs, const GLint *lens) {
    if (!strs || count <= 0) return;
    Hasher h;
    for (GLsizei i = 0; i < count; i++) {
        const char *s = strs[i];
        if (!s) continue;
        size_t n = (lens && lens[i] >= 0) ? (size_t) lens[i] : strlen(s);
        h.add(s, n);
    }
    std::lock_guard<std::mutex> l(g_mu);
    g_shaderHash[id] = h.str();
    g_deferred.erase(id);
}

static void do_compile(GLuint id, PFN_U orig) {
    double t0 = now_ms();
    std::string h;
    {
        std::lock_guard<std::mutex> l(g_mu);
        auto it = g_shaderHash.find(id);
        if (it != g_shaderHash.end()) h = it->second;
        if (g_skipOn && cache_ready() && r_CompileShader && r_GetShaderiv && !h.empty() &&
            g_goodSources.count(h)) {
            g_deferred.insert(id);
            g_st.skipped++;
            f_skipped++;
            return;
        }
    }
    orig(id);
    double ms = now_ms() - t0;
    GLint ok = 0;
    if (r_GetShaderiv) r_GetShaderiv(id, GL_COMPILE_STATUS, &ok);
    std::lock_guard<std::mutex> l(g_mu);
    g_deferred.erase(id);
    g_st.compiles++;
    g_st.compileMs += ms;
    f_compiles++;
    f_compileMs += (int) ms;
    if (!ok) { g_st.compileFails++; return; }
    if (!h.empty() && g_goodSources.insert(h).second) rec_simple(2, h);
}

// Caller holds g_mu.
static void compile_deferred(GLuint prog) {
    auto it = g_progShaders.find(prog);
    if (it == g_progShaders.end() || !r_CompileShader) return;
    for (GLuint s : it->second) {
        if (!g_deferred.count(s)) continue;
        r_CompileShader(s);
        g_deferred.erase(s);
        g_st.late++;
        f_late++;
    }
}

static void do_link(GLuint prog, PFN_U orig) {
    double t0 = now_ms();
    std::lock_guard<std::mutex> l(g_mu);
    std::string key;
    bool haveKey = program_key(prog, key);
    bool ready = cache_ready();
    bool hit = false;

    if (ready && haveKey) {
        auto it = g_cache.find(key);
        if (it != g_cache.end()) {
            drain_errors();
            p_ProgramBinary(prog, it->second.format, it->second.data.data(), (GLsizei) it->second.data.size());
            GLint status = 0;
            GLenum err = p_GetError();
            if (err == GL_NO_ERROR) p_GetProgramiv(prog, GL_LINK_STATUS, &status);
            if (err == GL_NO_ERROR && status) {
                hit = true;
            } else {
                g_st.loadFails++;
                g_cache.erase(it);
                rec_simple(3, key);
                drain_errors();
            }
        }
    }

    if (!hit) {
        if (ready) { r_ProgramParameteri(prog, GL_PROGRAM_BINARY_RETRIEVABLE_HINT, GL_TRUE); drain_errors(); }
        compile_deferred(prog);
        orig(prog);
        if (ready && haveKey) {
            GLint status = 0, len = 0;
            p_GetProgramiv(prog, GL_LINK_STATUS, &status);
            if (status) p_GetProgramiv(prog, GL_PROGRAM_BINARY_LENGTH, &len);
            if (status && len > 0) {
                Binary b{0, std::vector<uint8_t>((size_t) len)};
                GLsizei got = 0;
                p_GetProgramBinary(prog, len, &got, &b.format, b.data.data());
                if (got > 0) {
                    b.data.resize((size_t) got);
                    rec_program(key, b);
                    g_cache[key] = std::move(b);
                } else {
                    g_st.saveFails++;
                    drain_errors();
                }
            } else if (status) {
                g_st.saveFails++;
            }
        }
    }

    double ms = now_ms() - t0;
    g_st.links++;
    g_st.linkMs += ms;
    f_links++;
    f_linkMs += (int) ms;
    if (hit) { g_st.hits++; f_hits++; }
    else if (ready && haveKey) { g_st.misses++; f_misses++; }
}

// ---------------------------------------------------------------- hook trampolines
// One set per GL library (libGLESv2 / libGLESv3), each with its own backups.

template <int L>
struct GLHooks {
    static inline PFN_ShaderSource o_ShaderSource;
    static inline PFN_U o_CompileShader, o_LinkProgram, o_DeleteProgram, o_DeleteShader;
    static inline PFN_UU o_AttachShader, o_DetachShader;
    static inline PFN_BindAttrib o_BindAttribLocation;
    static inline PFN_ProgParam o_ProgramParameteri;
    static inline PFN_TFV o_TransformFeedbackVaryings;
    static inline PFN_GetShaderiv o_GetShaderiv;
    static inline PFN_GetShaderInfoLog o_GetShaderInfoLog;

    static void ShaderSource(GLuint id, GLsizei c, const GLchar *const *s, const GLint *n) {
        o_ShaderSource(id, c, s, n);
        ensure_init();
        on_shader_source(id, c, s, n);
    }
    static void CompileShader(GLuint id) { ensure_init(); do_compile(id, o_CompileShader); }
    static void LinkProgram(GLuint p) { ensure_init(); do_link(p, o_LinkProgram); }
    static void AttachShader(GLuint p, GLuint s) {
        o_AttachShader(p, s);
        std::lock_guard<std::mutex> l(g_mu);
        auto &v = g_progShaders[p];
        if (std::find(v.begin(), v.end(), s) == v.end()) v.push_back(s);
    }
    static void DetachShader(GLuint p, GLuint s) {
        o_DetachShader(p, s);
        std::lock_guard<std::mutex> l(g_mu);
        auto it = g_progShaders.find(p);
        if (it != g_progShaders.end()) it->second.erase(std::remove(it->second.begin(), it->second.end(), s), it->second.end());
    }
    static void BindAttribLocation(GLuint p, GLuint idx, const GLchar *name) {
        o_BindAttribLocation(p, idx, name);
        std::lock_guard<std::mutex> l(g_mu);
        g_progExtra[p].push_back("a" + std::to_string(idx) + "=" + (name ? name : ""));
    }
    static void ProgramParameteri(GLuint p, GLenum pname, GLint v) {
        o_ProgramParameteri(p, pname, v);
        if (pname == GL_PROGRAM_BINARY_RETRIEVABLE_HINT) return;
        std::lock_guard<std::mutex> l(g_mu);
        g_progExtra[p].push_back("p" + std::to_string(pname) + "=" + std::to_string(v));
    }
    static void TransformFeedbackVaryings(GLuint p, GLsizei c, const GLchar *const *v, GLenum m) {
        o_TransformFeedbackVaryings(p, c, v, m);
        std::lock_guard<std::mutex> l(g_mu);
        g_progNoCache.insert(p);
    }
    static void DeleteProgram(GLuint p) {
        o_DeleteProgram(p);
        std::lock_guard<std::mutex> l(g_mu);
        g_progShaders.erase(p);
        g_progExtra.erase(p);
        g_progNoCache.erase(p);
    }
    static void DeleteShader(GLuint s) {
        o_DeleteShader(s);
        std::lock_guard<std::mutex> l(g_mu);
        g_shaderHash.erase(s);
        g_deferred.erase(s);
    }
    static void GetShaderiv(GLuint s, GLenum pname, GLint *out) {
        o_GetShaderiv(s, pname, out);
        if (!out) return;
        std::lock_guard<std::mutex> l(g_mu);
        if (!g_deferred.count(s)) return;
        if (pname == GL_COMPILE_STATUS) *out = GL_TRUE;
        else if (pname == GL_INFO_LOG_LENGTH) *out = 0;
    }
    static void GetShaderInfoLog(GLuint s, GLsizei max, GLsizei *len, GLchar *buf) {
        o_GetShaderInfoLog(s, max, len, buf);
        std::lock_guard<std::mutex> l(g_mu);
        if (!g_deferred.count(s)) return;
        if (len) *len = 0;
        if (buf && max > 0) buf[0] = 0;
    }
};

static std::unordered_set<void *> g_hookedAddrs;
static int g_hookFails = 0;

template <typename F>
static bool hook_sym(void *lib, const char *name, F replace, F *backup) {
    void *sym = dlsym(lib, name);
    if (!sym) { LOGW("%s not found", name); return false; }
    if (g_hookedAddrs.count(sym)) return false;   // same code as another lib's export
    if (g_hook(sym, (void *) replace, (void **) backup) != 0 || !*backup) {
        LOGW("hook %s failed", name);
        g_hookFails++;
        return false;
    }
    g_hookedAddrs.insert(sym);
    return true;
}

template <int L>
static int hook_gl_lib(const char *libname) {
    void *lib = dlopen(libname, RTLD_NOW | RTLD_NOLOAD);
    if (!lib) { LOGI("%s not loaded, skipped", libname); return 0; }
    using H = GLHooks<L>;
    int n = 0;
    n += hook_sym(lib, "glShaderSource", &H::ShaderSource, &H::o_ShaderSource);
    n += hook_sym(lib, "glCompileShader", &H::CompileShader, &H::o_CompileShader);
    n += hook_sym(lib, "glLinkProgram", &H::LinkProgram, &H::o_LinkProgram);
    n += hook_sym(lib, "glAttachShader", &H::AttachShader, &H::o_AttachShader);
    n += hook_sym(lib, "glDetachShader", &H::DetachShader, &H::o_DetachShader);
    n += hook_sym(lib, "glBindAttribLocation", &H::BindAttribLocation, &H::o_BindAttribLocation);
    n += hook_sym(lib, "glProgramParameteri", &H::ProgramParameteri, &H::o_ProgramParameteri);
    n += hook_sym(lib, "glTransformFeedbackVaryings", &H::TransformFeedbackVaryings, &H::o_TransformFeedbackVaryings);
    n += hook_sym(lib, "glDeleteProgram", &H::DeleteProgram, &H::o_DeleteProgram);
    n += hook_sym(lib, "glDeleteShader", &H::DeleteShader, &H::o_DeleteShader);
    n += hook_sym(lib, "glGetShaderiv", &H::GetShaderiv, &H::o_GetShaderiv);
    n += hook_sym(lib, "glGetShaderInfoLog", &H::GetShaderInfoLog, &H::o_GetShaderInfoLog);

    if (!p_GetProgramiv) p_GetProgramiv = (PFN_GetProgramiv) dlsym(lib, "glGetProgramiv");
    if (!p_GetProgramBinary) p_GetProgramBinary = (PFN_GetProgramBinary) dlsym(lib, "glGetProgramBinary");
    if (!p_ProgramBinary) p_ProgramBinary = (PFN_ProgramBinary) dlsym(lib, "glProgramBinary");
    if (!p_GetError) p_GetError = (PFN_GetError) dlsym(lib, "glGetError");
    if (!p_GetString) p_GetString = (PFN_GetString) dlsym(lib, "glGetString");
    if (!r_CompileShader) r_CompileShader = H::o_CompileShader;
    if (!r_GetShaderiv) r_GetShaderiv = H::o_GetShaderiv;
    if (!r_ProgramParameteri) r_ProgramParameteri = H::o_ProgramParameteri;
    LOGI("%s: %d hooks installed", libname, n);
    return n;
}

// ---------------------------------------------------------------- frame timing

static PFN_Swap o_Swap;
static PFN_SwapDamage o_SwapDamage;
static std::atomic<pid_t> g_mainTid{0};

struct Window { int frames = 0, spikes = 0, big = 0; double worst = 0, start = 0; };
static Window g_win;

static void on_swap() {
    static thread_local double last = 0;
    static thread_local int count = 0;
    double t = now_ms();
    double dt = last > 0 ? t - last : 0;
    last = t;
    count++;
    pid_t tid = gettid();
    if (g_mainTid.load() == 0) {
        if (count >= 300) { g_mainTid = tid; g_win = Window(); g_win.start = t; LOGI("render thread %d", tid); }
        f_links = f_hits = f_misses = f_compiles = f_skipped = f_late = f_linkMs = f_compileMs = 0;
        return;
    }
    if (tid != g_mainTid.load()) return;

    g_win.frames++;
    if (dt > g_win.worst) g_win.worst = dt;
    if (dt >= 50) g_win.spikes++;
    if (dt >= 500) g_win.big++;
    if (dt >= 200) {
        LOGI("SPIKE %.0f ms: links %d (hits %d, misses %d, %d ms), compiles %d (%d ms), skipped %d, late %d",
             dt, f_links.load(), f_hits.load(), f_misses.load(), f_linkMs.load(), f_compiles.load(),
             f_compileMs.load(), f_skipped.load(), f_late.load());
    }
    f_links = f_hits = f_misses = f_compiles = f_skipped = f_late = f_linkMs = f_compileMs = 0;

    if (t - g_win.start >= 10000) {
        double secs = (t - g_win.start) / 1000.0;
        Stats s;
        size_t cached, good;
        {
            std::lock_guard<std::mutex> l(g_mu);
            s = g_st;
            cached = g_cache.size();
            good = g_goodSources.size();
        }
        LOGI("STATS %.0f fps, spikes>50ms %d, >500ms %d, worst %.0f ms | links %llu hits %llu misses %llu "
             "loadFails %llu saveFails %llu | compiles %llu skipped %llu late %llu fails %llu | cached %zu good %zu",
             g_win.frames / secs, g_win.spikes, g_win.big, g_win.worst, (unsigned long long) s.links,
             (unsigned long long) s.hits, (unsigned long long) s.misses, (unsigned long long) s.loadFails,
             (unsigned long long) s.saveFails, (unsigned long long) s.compiles, (unsigned long long) s.skipped,
             (unsigned long long) s.late, (unsigned long long) s.compileFails, cached, good);
        g_win = Window();
        g_win.start = t;
    }
}

static EGLBoolean SwapHook(EGLDisplay d, EGLSurface s) { on_swap(); return o_Swap(d, s); }
static EGLBoolean SwapDamageHook(EGLDisplay d, EGLSurface s, EGLint *r, EGLint n) {
    on_swap();
    return o_SwapDamage(d, s, r, n);
}

// ---------------------------------------------------------------- entry

static void start_module() {
    char mode[PROP_VALUE_MAX] = {0};
    char stats[PROP_VALUE_MAX] = {0};
    __system_property_get("debug.shaderstutterfix.mode", mode);
    __system_property_get("debug.shaderstutterfix.stats", stats);
    std::string m = mode;
    bool statsOn = strcmp(stats, "1") == 0;
    if (m == "off") g_cacheOn = g_skipOn = false;
    else if (m == "noskip") g_skipOn = false;
    else if (m == "nodisk") g_diskOn = false;
    else if (m == "clear") unlink(kCacheFile);
    if (!g_cacheOn) g_diskOn = false;
    LOGI("started in %s, mode '%s': cache %d, compile skip %d, disk %d, stats %d", kPackage, mode,
         g_cacheOn, g_skipOn, g_diskOn, statsOn);

    double t0 = now_ms();
    if (g_cacheOn) {
        hook_gl_lib<0>("libGLESv2.so");
        hook_gl_lib<1>("libGLESv3.so");
    }
    if (statsOn) {
        void *egl = dlopen("libEGL.so", RTLD_NOW | RTLD_NOLOAD);
        if (egl) {
            hook_sym(egl, "eglSwapBuffers", &SwapHook, &o_Swap);
            hook_sym(egl, "eglSwapBuffersWithDamageKHR", &SwapDamageHook, &o_SwapDamage);
        }
    }
    if (!finalize_tramps()) LOGW("trampolines not executable; hooks will crash");
    if (g_hookFails) LOGW("%d hooks failed", g_hookFails);
    LOGI("hooks ready in %.1f ms", now_ms() - t0);
}

// ---------------------------------------------------------------- Zygisk glue

class ShaderStutterFixModule : public zygisk::ModuleBase {
public:
    void onLoad(zygisk::Api *api, JNIEnv *env) override {
        api_ = api;
        env_ = env;
    }
    void preAppSpecialize(zygisk::AppSpecializeArgs *args) override {
        target_ = false;
        if (args->nice_name) {
            const char *name = env_->GetStringUTFChars(args->nice_name, nullptr);
            if (name) {
                target_ = strcmp(name, kPackage) == 0;
                env_->ReleaseStringUTFChars(args->nice_name, name);
            }
        }
        if (!target_) api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
    }
    void postAppSpecialize(const zygisk::AppSpecializeArgs *) override {
        if (target_) start_module();
    }
    void preServerSpecialize(zygisk::ServerSpecializeArgs *) override {
        api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
    }

private:
    zygisk::Api *api_ = nullptr;
    JNIEnv *env_ = nullptr;
    bool target_ = false;
};

REGISTER_ZYGISK_MODULE(ShaderStutterFixModule)
