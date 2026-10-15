#pragma once

#include <stdint.h>

#include "recomp.h"

namespace seh {

enum class Result { Continue, ResumeElsewhere, Unhandled };

// Raise `code` at guest address `addr`; resume_eip is where execution continues if a handler
// says ExceptionContinueExecution with the default Eip adjustment.
Result dispatch(Ctx* c, uint32_t code, uint32_t addr, uint32_t resume_eip, const uint32_t* params = nullptr,
                uint32_t nparams = 0);

}  // namespace seh
