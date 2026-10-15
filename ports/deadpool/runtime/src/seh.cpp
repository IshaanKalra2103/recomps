// Win32 structured exception dispatch for exceptions raised in place (int3, RaiseException).
//
// Handlers are called with an EXCEPTION_RECORD and CONTEXT in guest memory, walking the
// fs:[0] registration chain. "Continue execution" is supported when the handler resumes at
// the faulting instruction or the one after it (the guest code simply carries on with the
// registers from the CONTEXT); unwinding to an __except/catch block is not handled here.
#include "seh.h"

#include <string.h>

#include "dispatch.h"
#include "log.h"
#include "mem.h"
#include "thread.h"

namespace {

uint32_t& G32(uint32_t a) { return *(uint32_t*)(g_mem + a); }

constexpr uint32_t kCtxSize = 0x2CC;  // x86 CONTEXT

void fill_context(Ctx* c, uint32_t ctx, uint32_t eip) {
    memset(g_mem + ctx, 0, kCtxSize);
    G32(ctx + 0x00) = 0x1003F;  // CONTEXT_ALL (incl. debug registers)
    // Debug registers stay zero: there are no hardware breakpoints here.
    G32(ctx + 0x1C) = c->fcw;    // FloatSave.ControlWord
    G32(ctx + 0x20) = c->fsw;
    G32(ctx + 0x8C) = 0x2B;      // SegGs
    G32(ctx + 0x90) = 0x53;      // SegFs
    G32(ctx + 0x94) = 0x2B;
    G32(ctx + 0x98) = 0x2B;
    G32(ctx + 0x9C) = c->edi;
    G32(ctx + 0xA0) = c->esi;
    G32(ctx + 0xA4) = c->ebx;
    G32(ctx + 0xA8) = c->edx;
    G32(ctx + 0xAC) = c->ecx;
    G32(ctx + 0xB0) = c->eax;
    G32(ctx + 0xB4) = c->ebp;
    G32(ctx + 0xB8) = eip;
    G32(ctx + 0xBC) = 0x23;      // SegCs
    G32(ctx + 0xC0) = 0x202;     // EFlags
    G32(ctx + 0xC4) = c->esp;
    G32(ctx + 0xC8) = 0x2B;      // SegSs
    G32(ctx + 0xCC + 24) = c->mxcsr;  // ExtendedRegisters (FXSAVE) MXCSR
}

void load_context(Ctx* c, uint32_t ctx) {
    c->edi = G32(ctx + 0x9C);
    c->esi = G32(ctx + 0xA0);
    c->ebx = G32(ctx + 0xA4);
    c->edx = G32(ctx + 0xA8);
    c->ecx = G32(ctx + 0xAC);
    c->eax = G32(ctx + 0xB0);
    c->ebp = G32(ctx + 0xB4);
    c->esp = G32(ctx + 0xC4);
}

}  // namespace

namespace seh {

Result dispatch(Ctx* c, uint32_t code, uint32_t addr, uint32_t resume_eip, const uint32_t* params, uint32_t nparams) {
    // Keep the records below the current stack pointer, like the kernel does.
    uint32_t saved_esp = c->esp;
    uint32_t frame_top = (c->esp - 0x400) & ~15u;
    uint32_t ctx = frame_top - kCtxSize;
    uint32_t rec = ctx - 0x50;
    c->esp = rec - 16;
    memset(g_mem + rec, 0, 0x50);
    G32(rec + 0x00) = code;
    G32(rec + 0x04) = 0;  // ExceptionFlags
    G32(rec + 0x08) = 0;  // ExceptionRecord
    G32(rec + 0x0C) = addr;
    G32(rec + 0x10) = nparams;
    for (uint32_t i = 0; i < nparams && i < 15; i++) G32(rec + 0x14 + 4 * i) = params[i];
    // CONTEXT holds the state as of the exception (stack as the guest had it).
    uint32_t guest_esp = saved_esp;
    c->esp = saved_esp;
    fill_context(c, ctx, addr);
    c->esp = rec - 16;
    (void)guest_esp;

    uint32_t frame = G32(c->fs_base);
    int depth = 0;
    while (frame && frame != 0xFFFFFFFFu && depth++ < 64) {
        uint32_t handler = G32(frame + 4);
        LOG("SEH: exception %08x at %08x -> handler %08x (frame %08x)", code, addr, handler, frame);
        uint32_t disp = call_guest(c, handler, {rec, frame, ctx, 0}, CallConv::Cdecl);
        if (disp == 0) {  // ExceptionContinueExecution
            uint32_t eip = G32(ctx + 0xB8);
            load_context(c, ctx);
            if (eip != resume_eip && eip != addr) {
                LOG("SEH: handler resumed at %08x (expected %08x)", eip, resume_eip);
                return Result::ResumeElsewhere;
            }
            return Result::Continue;
        }
        if (disp != 1) {
            LOG("SEH: handler returned disposition %u", disp);
            break;
        }
        frame = G32(frame);
    }
    c->esp = saved_esp;
    return Result::Unhandled;
}

}  // namespace seh
