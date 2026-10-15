// Persistent Metal shader cache: avoids compile hitches the first time a shader is drawn.
//
// - Every MSL source we compile is saved under ~/Library/Application Support/DeadpoolRecomp/
//   shadercache/msl, and recompiled on background threads at the next startup (while the logos
//   and menus run), so later runs find them ready.
// - Shaders the game creates during loading are compiled in the background right away.
// - Compiled pipelines go into a Metal binary archive (pipelines.metalar) that pipeline creation
//   consults on later runs, skipping the GPU-side compile.
#pragma once

#import <Metal/Metal.h>

#include <string>

namespace d3d::shader_cache {

void init(id<MTLDevice> dev);
// The compiled library for this source (compiling it now, or waiting for a background compile).
// nil if it does not compile; `error` then holds the compiler message.
id<MTLLibrary> library(const std::string& src, bool precise, std::string* error = nullptr);
// Non-blocking: the library if it is compiled (*ready = true; nil then means it failed);
// otherwise a background compile is started (or already running) and *ready = false.
id<MTLLibrary> library_async(const std::string& src, bool precise, bool* ready, std::string* error = nullptr);
// Start compiling in the background (no-op if already compiled or in flight).
void prefetch(const std::string& src, bool precise);
// Pipeline creation: archives to search, and recording of newly created pipelines.
NSArray<id<MTLBinaryArchive>>* archives();
// `fragment_live`: the fragment function writes an enabled attachment or depth. Pipelines whose
// fragment stage compiles away are kept out of the archive (Metal refuses to write it otherwise).
void pipeline_created(MTLRenderPipelineDescriptor* pd, bool fragment_live);
// Write the pipeline archive if it gained entries (background unless `wait`).
void flush(bool wait);

}  // namespace d3d::shader_cache
