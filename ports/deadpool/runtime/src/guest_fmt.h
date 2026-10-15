// printf/scanf over guest memory with MSVC semantics (32-bit va_list on the guest stack).
#pragma once

#include <stdint.h>

#include <string>
#include <vector>

namespace gfmt {

// Format with a guest va_list. `wide` selects the wide-API rules: the format string is
// UTF-16 and %s/%c take wide arguments (%S/%hs narrow). Result is UTF-8.
std::string format(uint32_t fmt, uint32_t va, bool wide);

// Scan `input` with guest format string; pointers come from the guest va_list. `secure`
// selects the _s variants (%s/%c/%[ take a buffer size argument). Returns assigned count
// (or -1 on input failure before any conversion).
int scan(const std::string& input, uint32_t fmt, uint32_t va, bool wide, bool secure);

}  // namespace gfmt
