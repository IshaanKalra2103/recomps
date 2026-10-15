// nvtt.dll (NVIDIA Texture Tools): DP.exe only constructs and configures these option objects
// (Compressor::process is never imported), so thiscall stubs with matching pops suffice.
#include "hle.h"

#define NVTT_CTOR(sym, name) \
    HLE_NAMED(nvtt, sym, name) { c->eax = c->ecx; c->esp += 4; }
#define NVTT_VOID(sym, name, nargs) \
    HLE_NAMED(nvtt, sym, name) { c->eax = 0; c->esp += 4 + 4 * (nargs); }

NVTT_CTOR(__0CompressionOptions_nvtt__QAE_XZ, "??0CompressionOptions@nvtt@@QAE@XZ")
NVTT_CTOR(__0Compressor_nvtt__QAE_XZ, "??0Compressor@nvtt@@QAE@XZ")
NVTT_CTOR(__0InputOptions_nvtt__QAE_XZ, "??0InputOptions@nvtt@@QAE@XZ")
NVTT_CTOR(__0OutputOptions_nvtt__QAE_XZ, "??0OutputOptions@nvtt@@QAE@XZ")
NVTT_VOID(__1CompressionOptions_nvtt__QAE_XZ, "??1CompressionOptions@nvtt@@QAE@XZ", 0)
NVTT_VOID(__1Compressor_nvtt__QAE_XZ, "??1Compressor@nvtt@@QAE@XZ", 0)
NVTT_VOID(__1InputOptions_nvtt__QAE_XZ, "??1InputOptions@nvtt@@QAE@XZ", 0)
NVTT_VOID(__1OutputOptions_nvtt__QAE_XZ, "??1OutputOptions@nvtt@@QAE@XZ", 0)
NVTT_VOID(_enableCudaAcceleration_Compressor_nvtt__QAEX_N_Z, "?enableCudaAcceleration@Compressor@nvtt@@QAEX_N@Z", 1)
NVTT_VOID(_setErrorHandler_OutputOptions_nvtt__QAEXPAUErrorHandler_2__Z,
          "?setErrorHandler@OutputOptions@nvtt@@QAEXPAUErrorHandler@2@@Z", 1)
NVTT_VOID(_setFormat_CompressionOptions_nvtt__QAEXW4Format_2__Z, "?setFormat@CompressionOptions@nvtt@@QAEXW4Format@2@@Z", 1)
NVTT_VOID(_setMipmapGeneration_InputOptions_nvtt__QAEX_NH_Z, "?setMipmapGeneration@InputOptions@nvtt@@QAEX_NH@Z", 2)
NVTT_VOID(_setOutputHandler_OutputOptions_nvtt__QAEXPAUOutputHandler_2__Z,
          "?setOutputHandler@OutputOptions@nvtt@@QAEXPAUOutputHandler@2@@Z", 1)
NVTT_VOID(_setQuality_CompressionOptions_nvtt__QAEXW4Quality_2__Z, "?setQuality@CompressionOptions@nvtt@@QAEXW4Quality@2@@Z", 1)
NVTT_VOID(_setTextureLayout_InputOptions_nvtt__QAEXW4TextureType_2_HHH_Z,
          "?setTextureLayout@InputOptions@nvtt@@QAEXW4TextureType@2@HHH@Z", 4)
HLE_NAMED(nvtt, _setMipmapData_InputOptions_nvtt__QAE_NPBXHHHHH_Z, "?setMipmapData@InputOptions@nvtt@@QAE_NPBXHHHHH@Z") {
    c->eax = 1;
    c->esp += 4 + 4 * 6;
}
