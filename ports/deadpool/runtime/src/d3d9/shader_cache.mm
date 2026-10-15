#include "shader_cache.h"

#include <dirent.h>
#include <stdio.h>
#include <sys/stat.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "../log.h"

namespace d3d::shader_cache {
namespace {

std::mutex g_lock;
std::condition_variable g_cv;
std::unordered_map<uint64_t, id<MTLLibrary>> g_done;  // nil entries: failed to compile
std::unordered_map<uint64_t, std::string> g_errors;
std::unordered_set<uint64_t> g_pending;
std::unordered_set<uint64_t> g_saved;  // sources already in the store

id<MTLDevice> g_dev = nil;
dispatch_queue_t g_compile_q = nullptr;  // concurrent: background compiles
dispatch_queue_t g_archive_q = nullptr;  // serial: archive additions and writes
std::string g_dir;

// Pipeline archives are written in segments: each flush saves only the pipelines created since
// the previous one, as its own file under shadercache/pipelines. Startup loads every segment
// (read-only) for lookups. Metal's archive writer occasionally rejects one pipeline ("expecting
// 'fragment' stage in pipeline no. N") and with it the whole file, so a segment keeps its
// descriptors: the named pipeline is dropped and the segment rebuilt from the rest.
NSArray<id<MTLBinaryArchive>>* g_archives = nil;
id<MTLBinaryArchive> g_segment = nil;                    // archive queue only
NSMutableArray<MTLRenderPipelineDescriptor*>* g_segment_descs = nil;
bool g_archiving = false;
int g_segment_seq = 0;
constexpr int kMaxSegments = 24;
std::atomic<int> g_prewarm_left{0};
std::atomic<int> g_prewarm_total{0};
double g_prewarm_start = 0;

double now_ms() {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

uint64_t fnv64(const std::string& s) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (unsigned char ch : s) h = (h ^ ch) * 0x100000001b3ull;
    return h;
}

uint64_t key_of(const std::string& src, bool precise) { return fnv64(src) ^ (precise ? 0x9E3779B97F4A7C15ull : 0); }

std::string source_path(uint64_t key, bool precise) {
    char name[64];
    snprintf(name, sizeof name, "/msl/%016llx.%c.metal", (unsigned long long)key, precise ? 'p' : 'f');
    return g_dir + name;
}

bool write_file(const std::string& path, const void* data, size_t n) {
    std::string tmp = path + ".tmp" + std::to_string(getpid());
    FILE* f = fopen(tmp.c_str(), "wb");
    if (!f) return false;
    bool ok = fwrite(data, 1, n, f) == n;
    ok &= fclose(f) == 0;
    if (ok) ok = rename(tmp.c_str(), path.c_str()) == 0;
    if (!ok) unlink(tmp.c_str());
    return ok;
}

id<MTLLibrary> compile(const std::string& src, bool precise, std::string* error) {
    MTLCompileOptions* opts = [MTLCompileOptions new];
    if (precise) opts.fastMathEnabled = NO;
    NSError* err = nil;
    id<MTLLibrary> lib = [g_dev newLibraryWithSource:[NSString stringWithUTF8String:src.c_str()] options:opts error:&err];
    if (!lib && error) *error = err ? err.localizedDescription.UTF8String : "?";
    return lib;
}

// Compile and publish a source that the caller marked pending.
void compile_pending(uint64_t key, const std::string& src, bool precise) {
    std::string error;
    id<MTLLibrary> lib = compile(src, precise, &error);
    bool save = false;
    {
        std::lock_guard<std::mutex> l(g_lock);
        g_done[key] = lib;
        if (!lib) g_errors[key] = error;
        g_pending.erase(key);
        save = lib && g_saved.insert(key).second;
    }
    g_cv.notify_all();
    if (save) write_file(source_path(key, precise), src.data(), src.size());
}

std::string read_file(const std::string& path) {
    std::string out;
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return out;
    char buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
    fclose(f);
    return out;
}

void load_archives() {
    std::string dir = g_dir + "/pipelines";
    mkdir(dir.c_str(), 0755);
    unlink((g_dir + "/pipelines.metalar").c_str());  // single-file format from an earlier build
    std::vector<std::string> files;
    if (DIR* d = opendir(dir.c_str())) {
        while (dirent* e = readdir(d)) {
            std::string n = e->d_name;
            if (n.size() > 8 && n.compare(n.size() - 8, 8, ".metalar") == 0) files.push_back(dir + "/" + n);
            else if (n.find(".tmp") != std::string::npos) unlink((dir + "/" + n).c_str());
        }
        closedir(d);
    }
    if ((int)files.size() > kMaxSegments) {  // too fragmented: start over (macOS's cache still helps)
        for (auto& f : files) unlink(f.c_str());
        files.clear();
        LOG("shader cache: pipeline archive had too many segments; rebuilding it");
    }
    NSMutableArray<id<MTLBinaryArchive>>* list = [NSMutableArray array];
    off_t bytes = 0;
    for (auto& f : files) {
        MTLBinaryArchiveDescriptor* ad = [MTLBinaryArchiveDescriptor new];
        ad.url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:f.c_str()]];
        NSError* err = nil;
        id<MTLBinaryArchive> a = [g_dev newBinaryArchiveWithDescriptor:ad error:&err];
        struct stat st;
        if (a && stat(f.c_str(), &st) == 0) {
            [list addObject:a];
            bytes += st.st_size;
        } else {
            unlink(f.c_str());
        }
    }
    g_archives = list;
    g_archiving = true;
    if (list.count) LOG("shader cache: %lu pipeline archive segments, %.1f MB", (unsigned long)list.count, bytes / 1048576.0);
}

void new_segment() {
    g_segment = [g_dev newBinaryArchiveWithDescriptor:[MTLBinaryArchiveDescriptor new] error:nil];
    g_segment_descs = [NSMutableArray array];
}

// Archive queue: write the current segment; drop pipelines Metal refuses until it succeeds.
void write_segment() {
    if (!g_segment || !g_segment_descs.count) return;
    std::string dir = g_dir + "/pipelines";
    char name[96];
    snprintf(name, sizeof name, "/%d-%ld-%d.metalar", getpid(), (long)time(nullptr), g_segment_seq++);
    std::string path = dir + name, tmp = path + ".tmp";
    NSURL* url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:tmp.c_str()]];
    for (int attempt = 0; attempt < 8 && g_segment_descs.count; attempt++) {
        NSError* err = nil;
        if ([g_segment serializeToURL:url error:&err] && rename(tmp.c_str(), path.c_str()) == 0) {
            new_segment();
            return;
        }
        unlink(tmp.c_str());
        std::string msg = err ? err.localizedDescription.UTF8String : "";
        size_t at = msg.find("pipeline no. '");
        if (at == std::string::npos) break;
        long bad = strtol(msg.c_str() + at + 14, nullptr, 10);
        if (bad < 0 || bad >= (long)g_segment_descs.count) break;
        [g_segment_descs removeObjectAtIndex:(NSUInteger)bad];
        NSArray<MTLRenderPipelineDescriptor*>* keep = g_segment_descs;
        new_segment();
        for (MTLRenderPipelineDescriptor* pd in keep)
            if ([g_segment addRenderPipelineFunctionsWithDescriptor:pd error:nil]) [g_segment_descs addObject:pd];
    }
    LOG("shader cache: could not write a pipeline archive segment; discarding it");
    new_segment();
}

}  // namespace

void init(id<MTLDevice> dev) {
    g_dev = dev;
    g_compile_q = dispatch_queue_create("shader-compile", DISPATCH_QUEUE_CONCURRENT);
    g_archive_q = dispatch_queue_create("pipeline-archive", DISPATCH_QUEUE_SERIAL);
    g_dir = std::string(getenv("HOME")) + "/Library/Application Support/DeadpoolRecomp/shadercache";
    mkdir(g_dir.c_str(), 0755);
    mkdir((g_dir + "/msl").c_str(), 0755);
    load_archives();
    dispatch_sync(g_archive_q, ^{ new_segment(); });

    // Recompile everything earlier runs needed. With macOS's own shader cache warm this takes
    // well under a second; from cold it runs on all cores alongside the boot sequence.
    std::vector<std::pair<std::string, bool>> files;
    if (DIR* dir = opendir((g_dir + "/msl").c_str())) {
        while (dirent* e = readdir(dir)) {
            std::string n = e->d_name;
            if (n.size() < 9 || n.compare(n.size() - 6, 6, ".metal") != 0) continue;
            files.push_back({g_dir + "/msl/" + n, n.find(".p.metal") != std::string::npos});
        }
        closedir(dir);
    }
    g_prewarm_total = (int)files.size();
    g_prewarm_left = (int)files.size();
    g_prewarm_start = now_ms();
    for (auto& [path, precise] : files) {
        std::string p = path;
        bool pr = precise;
        dispatch_async(g_compile_q, ^{
            std::string src = read_file(p);
            if (!src.empty()) {
                uint64_t key = key_of(src, pr);
                bool mine = false;
                {
                    std::lock_guard<std::mutex> l(g_lock);
                    g_saved.insert(key);
                    if (!g_done.count(key) && !g_pending.count(key)) {
                        g_pending.insert(key);
                        mine = true;
                    }
                }
                if (mine) compile_pending(key, src, pr);
            }
            if (--g_prewarm_left == 0)
                LOG("shader cache: prewarmed %d shaders in %.0f ms", g_prewarm_total.load(), now_ms() - g_prewarm_start);
        });
    }
}

id<MTLLibrary> library(const std::string& src, bool precise, std::string* error) {
    uint64_t key = key_of(src, precise);
    {
        std::unique_lock<std::mutex> l(g_lock);
        for (;;) {
            auto it = g_done.find(key);
            if (it != g_done.end()) {
                if (!it->second && error) *error = g_errors[key];
                return it->second;
            }
            if (!g_pending.count(key)) break;
            g_cv.wait(l);  // a background compile of this exact source is running
        }
        g_pending.insert(key);
    }
    compile_pending(key, src, precise);
    std::lock_guard<std::mutex> l(g_lock);
    if (!g_done[key] && error) *error = g_errors[key];
    return g_done[key];
}

id<MTLLibrary> library_async(const std::string& src, bool precise, bool* ready, std::string* error) {
    uint64_t key = key_of(src, precise);
    {
        std::lock_guard<std::mutex> l(g_lock);
        auto it = g_done.find(key);
        if (it != g_done.end()) {
            *ready = true;
            if (!it->second && error) *error = g_errors[key];
            return it->second;
        }
        *ready = false;
        if (g_pending.count(key)) return nil;
        g_pending.insert(key);
    }
    std::string copy = src;
    dispatch_async(g_compile_q, ^{ compile_pending(key, copy, precise); });
    return nil;
}

void prefetch(const std::string& src, bool precise) {
    uint64_t key = key_of(src, precise);
    {
        std::lock_guard<std::mutex> l(g_lock);
        if (g_done.count(key) || g_pending.count(key)) return;
        g_pending.insert(key);
    }
    std::string copy = src;
    dispatch_async(g_compile_q, ^{ compile_pending(key, copy, precise); });
}

NSArray<id<MTLBinaryArchive>>* archives() { return g_archives; }

void pipeline_created(MTLRenderPipelineDescriptor* pd, bool fragment_live) {
    // Pipelines whose fragment stage produces nothing (depth/stencil-only passes) lose that stage
    // when compiled, which the archive writer rejects; they are cheap to build anyway.
    if (!g_archiving || !fragment_live) return;
    MTLRenderPipelineDescriptor* copy = [pd copy];
    copy.binaryArchives = nil;
    dispatch_async(g_archive_q, ^{
        if ([g_segment addRenderPipelineFunctionsWithDescriptor:copy error:nil]) [g_segment_descs addObject:copy];
    });
}

void flush(bool wait) {
    if (!g_archiving) return;
    if (wait) dispatch_sync(g_archive_q, ^{ write_segment(); });
    else dispatch_async(g_archive_q, ^{ write_segment(); });
}

}  // namespace d3d::shader_cache

// Called on the way out of the process (ExitProcess, end of main).
void d3d_shutdown_flush() {
    if (d3d::shader_cache::archives()) d3d::shader_cache::flush(true);
}
