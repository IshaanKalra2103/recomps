#include "sm3_msl.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include <algorithm>
#include <array>
#include <map>
#include <set>
#include <sstream>

namespace sm3 {
namespace {

enum RegType {
    R_TEMP = 0, R_INPUT = 1, R_CONST = 2, R_ADDR = 3 /* a0 (VS) / t# (PS<3) */, R_RASTOUT = 4, R_ATTROUT = 5,
    R_OUTPUT = 6, R_CONSTINT = 7, R_COLOROUT = 8, R_DEPTHOUT = 9, R_SAMPLER = 10, R_CONST2 = 11,
    R_CONST3 = 12, R_CONST4 = 13, R_CONSTBOOL = 14, R_LOOP = 15, R_TEMPF16 = 16, R_MISC = 17, R_LABEL = 18,
    R_PREDICATE = 19
};

enum Op {
    NOP = 0, MOV, ADD, SUB, MAD, MUL, RCP, RSQ, DP3, DP4, MIN, MAX, SLT, SGE, EXP, LOG, LIT, DST, LRP, FRC,
    M4x4, M4x3, M3x4, M3x3, M3x2, CALL, CALLNZ, LOOP, RET, ENDLOOP, LABEL, DCL, POW, CRS, SGN, ABS, NRM,
    SINCOS, REP, ENDREP, IF, IFC, ELSE, ENDIF, BREAK, BREAKC, MOVA, DEFB, DEFI,
    OP_TEXCOORD = 64, TEXKILL = 65, TEX = 66, EXPP = 78, LOGP = 79, CND = 80, DEF = 81, CMP = 88, BEM = 89,
    DP2ADD = 90, DSX = 91, DSY = 92, TEXLDD = 93, SETP = 94, TEXLDL = 95, BREAKP = 96,
    PHASE = 0xFFFD, COMMENT = 0xFFFE, END = 0xFFFF
};

uint32_t reg_type(uint32_t t) { return ((t >> 28) & 7) | ((t >> 8) & 0x18); }
uint32_t reg_num(uint32_t t) { return t & 0x7FF; }

struct Src {
    uint32_t type = 0, num = 0, swz = 0xE4, mod = 0;
    bool rel = false;
    uint32_t rel_type = 0, rel_num = 0, rel_comp = 0;
};

struct Dst {
    uint32_t type = 0, num = 0, mask = 0xF, mod = 0, shift = 0;
};

struct Insn {
    uint32_t op = 0, control = 0;
    bool predicated = false;
    bool has_dst = false;
    Dst dst;
    Src src[4];
    int nsrc = 0;
    Src pred;
    uint32_t extra[4] = {};  // def literals / dcl token
    size_t pos = 0;
};

// Number of (dst, src) parameters for each opcode.
bool op_params(uint32_t op, int* nd, int* ns) {
    *nd = 1;
    switch (op) {
        case NOP: case RET: case ENDLOOP: case ENDREP: case ELSE: case ENDIF: case BREAK: case PHASE:
            *nd = 0; *ns = 0; return true;
        case MOV: case RCP: case RSQ: case EXP: case LOG: case LIT: case FRC: case ABS: case NRM:
        case MOVA: case EXPP: case LOGP: case DSX: case DSY: case SGN:
            *ns = 1; return true;
        case ADD: case SUB: case MUL: case DP3: case DP4: case MIN: case MAX: case SLT: case SGE: case DST:
        case M4x4: case M4x3: case M3x4: case M3x3: case M3x2: case POW: case CRS: case TEX: case SETP:
        case TEXLDL:
            *ns = 2; return true;
        case MAD: case LRP: case CND: case CMP: case DP2ADD:
            *ns = 3; return true;
        case TEXLDD:
            *ns = 4; return true;
        case SINCOS:
            *ns = 1; return true;  // vs/ps_2_0 encode two extra constants; handled by length
        case CALL: case LOOP: case REP: case IF: case LABEL:
            *nd = 0; *ns = 1; return true;
        case CALLNZ: case IFC: case BREAKC:
            *nd = 0; *ns = 2; return true;
        case BREAKP:
            *nd = 0; *ns = 1; return true;
        case TEXKILL:
            *ns = 0; return true;  // operand is encoded as a destination token
        default:
            return false;
    }
}

struct Decoder {
    const uint32_t* code;
    size_t n;
    size_t pos = 1;
    int major = 0, minor = 0;
    bool pixel = false;
    std::string err;

    Src read_src() {
        Src s;
        uint32_t t = code[pos++];
        s.type = reg_type(t);
        s.num = reg_num(t);
        s.swz = (t >> 16) & 0xFF;
        s.mod = (t >> 24) & 0xF;
        if (t & (1u << 13)) {
            s.rel = true;
            if (major >= 2) {
                uint32_t r = code[pos++];
                s.rel_type = reg_type(r);
                s.rel_num = reg_num(r);
                s.rel_comp = (r >> 16) & 3;
            } else {
                s.rel_type = R_ADDR;
                s.rel_comp = 0;
            }
        }
        return s;
    }
    Dst read_dst() {
        Dst d;
        uint32_t t = code[pos++];
        d.type = reg_type(t);
        d.num = reg_num(t);
        d.mask = (t >> 16) & 0xF;
        d.mod = (t >> 20) & 0xF;
        d.shift = (t >> 24) & 0xF;
        if (t & (1u << 13) && major >= 3) pos++;  // relative output addressing (rare): ignore offset token
        return d;
    }
    bool next(Insn* in) {
        while (pos < n) {
            uint32_t tok = code[pos];
            uint32_t op = tok & 0xFFFF;
            if (op == COMMENT) {
                pos += 1 + ((tok >> 16) & 0x7FFF);
                continue;
            }
            if (op == END) return false;
            in->pos = pos;
            in->op = op;
            in->control = (tok >> 16) & 0xFF;
            in->predicated = (tok >> 28) & 1;
            size_t len = (tok >> 24) & 0xF;
            size_t start = ++pos;
            in->nsrc = 0;
            in->has_dst = false;
            if (op == DCL) {
                in->extra[0] = code[pos++];
                in->dst = read_dst();
                in->has_dst = true;
            } else if (op == DEF || op == DEFI) {
                in->dst = read_dst();
                in->has_dst = true;
                for (int i = 0; i < 4; i++) in->extra[i] = code[pos++];
            } else if (op == DEFB) {
                in->dst = read_dst();
                in->has_dst = true;
                in->extra[0] = code[pos++];
            } else {
                int nd, ns;
                if (!op_params(op, &nd, &ns)) {
                    char b[64];
                    snprintf(b, sizeof b, "unsupported opcode %u", op);
                    err = b;
                    return false;
                }
                if (nd || op == TEXKILL) {
                    in->dst = read_dst();
                    in->has_dst = true;
                }
                if (in->predicated) in->pred = read_src();
                for (int i = 0; i < ns && pos < start + (len ? len : 99); i++) in->src[in->nsrc++] = read_src();
            }
            if (major >= 2 && len) pos = start + len;  // honour the encoded length (skips sincos extras)
            return true;
        }
        return false;
    }
};

const char* kComp = "xyzw";

std::string mask_str(uint32_t m) {
    std::string s;
    for (int i = 0; i < 4; i++)
        if (m & (1 << i)) s += kComp[i];
    return s;
}

std::string swz_str(uint32_t swz) {
    std::string s;
    for (int i = 0; i < 4; i++) s += kComp[(swz >> (2 * i)) & 3];
    return s;
}

std::string fnum(uint32_t bits) {
    float f;
    memcpy(&f, &bits, 4);
    char buf[64];
    if (f != f) return "NAN";
    if (f == INFINITY) return "INFINITY";
    if (f == -INFINITY) return "(-INFINITY)";
    snprintf(buf, sizeof buf, "%.9g", f);
    std::string s = buf;
    if (s.find_first_of(".eEn") == std::string::npos) s += ".0";
    return "float(" + s + ")";
}

}  // namespace

std::string semantic_name(uint8_t usage, uint8_t index) {
    static const char* names[] = {"POSITION", "BLENDWEIGHT", "BLENDINDICES", "NORMAL", "PSIZE",
                                  "TEXCOORD", "TANGENT", "BINORMAL", "TESSFACTOR", "POSITIONT",
                                  "COLOR", "FOG", "DEPTH", "SAMPLE"};
    std::string n = usage < 14 ? names[usage] : "U" + std::to_string(usage);
    return n + std::to_string(index);
}

bool parse(const uint32_t* code, size_t max_words, ShaderInfo* info, size_t* words_out) {
    uint32_t ver = code[0];
    info->pixel = (ver >> 16) == 0xFFFF;
    if ((ver >> 16) != 0xFFFF && (ver >> 16) != 0xFFFE) {
        info->error = "bad version token";
        return false;
    }
    info->major = (ver >> 8) & 0xFF;
    info->minor = ver & 0xFF;
    Decoder d{code, max_words};
    d.major = info->major;
    d.minor = info->minor;
    d.pixel = info->pixel;
    Insn in;
    std::set<uint32_t> pre2_inputs;
    auto note_src = [&](const Src& s) {
        if (s.type == R_CONST || s.type == R_CONST2 || s.type == R_CONST3 || s.type == R_CONST4) {
            int base = s.type == R_CONST ? 0 : s.type == R_CONST2 ? 2048 : s.type == R_CONST3 ? 4096 : 6144;
            info->max_const = std::max(info->max_const, (int)(s.num + base));
            if (s.rel) info->relative_consts = true;
        }
        if (s.type == R_MISC && s.num == 0) info->uses_vpos = true;
        if (s.type == R_MISC && s.num == 1) info->uses_vface = true;
        if (info->pixel && info->major < 3 && (s.type == R_INPUT || s.type == R_ADDR)) pre2_inputs.insert(s.type * 100 + s.num);
    };
    while (d.next(&in)) {
        if (in.op == DCL) {
            uint32_t dcl = in.extra[0];
            if (in.dst.type == R_SAMPLER) {
                uint32_t tt = (dcl >> 27) & 0xF;
                info->samplers_used |= 1u << in.dst.num;
                info->sampler_type[in.dst.num & 15] = tt == 3 ? TexType::Cube : tt == 4 ? TexType::Volume : TexType::Tex2D;
            } else if (in.dst.type == R_INPUT || (info->pixel && in.dst.type == R_ADDR)) {
                IoReg r;
                r.usage = (uint8_t)(dcl & 0x1F);
                r.index = (uint8_t)((dcl >> 16) & 0xF);
                r.reg = (uint8_t)in.dst.num;
                r.mask = (uint8_t)in.dst.mask;
                if (info->pixel && info->major < 3) {
                    r.usage = in.dst.type == R_ADDR ? TEXCOORD : COLOR;
                    r.index = (uint8_t)in.dst.num;
                    r.reg = (uint8_t)(in.dst.num + (in.dst.type == R_ADDR ? 100 : 0));
                }
                info->inputs.push_back(r);
            } else if (in.dst.type == R_OUTPUT) {
                IoReg r;
                r.usage = (uint8_t)(dcl & 0x1F);
                r.index = (uint8_t)((dcl >> 16) & 0xF);
                r.reg = (uint8_t)in.dst.num;
                r.mask = (uint8_t)in.dst.mask;
                info->outputs.push_back(r);
            } else if (in.dst.type == R_MISC) {
                if (in.dst.num == 0) info->uses_vpos = true;
                else info->uses_vface = true;
            }
            continue;
        }
        if (in.has_dst) {
            if (in.dst.type == R_COLOROUT) info->color_outputs |= 1u << in.dst.num;
            if (in.dst.type == R_DEPTHOUT) info->writes_depth = true;
            if (!info->pixel && info->major < 3) {
                // Legacy VS outputs become semantic outputs.
                IoReg r{0, 0, 0, 0xF};
                bool add = true;
                if (in.dst.type == R_RASTOUT) {
                    if (in.dst.num == 0) { r.usage = POSITION; r.index = 0; r.reg = 200; }
                    else if (in.dst.num == 1) { r.usage = FOG; r.index = 0; r.reg = 201; }
                    else { r.usage = PSIZE; r.index = 0; r.reg = 202; }
                } else if (in.dst.type == R_ATTROUT) {
                    r.usage = COLOR; r.index = (uint8_t)in.dst.num; r.reg = (uint8_t)(210 + in.dst.num);
                } else if (in.dst.type == R_OUTPUT) {
                    r.usage = TEXCOORD; r.index = (uint8_t)in.dst.num; r.reg = (uint8_t)(220 + in.dst.num);
                } else {
                    add = false;
                }
                if (add) {
                    bool dup = false;
                    for (auto& o : info->outputs) dup |= o.reg == r.reg;
                    if (!dup) info->outputs.push_back(r);
                }
            }
        }
        for (int i = 0; i < in.nsrc; i++) {
            note_src(in.src[i]);
            if (in.src[i].type == R_SAMPLER && info->major < 2) info->samplers_used |= 1u << in.src[i].num;
        }
    }
    if (!d.err.empty()) {
        info->error = d.err;
        return false;
    }
    // ps_2_x: inputs used without dcl (rare) still need declaring.
    if (info->pixel && info->major < 3) {
        for (uint32_t k : pre2_inputs) {
            uint8_t reg = (uint8_t)((k / 100 == R_ADDR ? 100 : 0) + k % 100);
            bool have = false;
            for (auto& i : info->inputs) have |= i.reg == reg;
            if (!have) info->inputs.push_back({(uint8_t)(k / 100 == R_ADDR ? TEXCOORD : COLOR), (uint8_t)(k % 100), reg, 0xF});
        }
    }
    if (words_out) *words_out = d.pos + 1;
    return true;
}

namespace {

struct Gen {
    const uint32_t* code;
    size_t words;
    const ShaderInfo& info;
    const Variant& var;
    std::ostringstream o;
    int indent = 1;
    std::map<uint32_t, std::array<uint32_t, 4>> defs;   // c# defined locally
    std::map<uint32_t, std::array<uint32_t, 4>> defis;  // i#
    std::map<uint32_t, uint32_t> defbs;                 // b#
    std::map<uint32_t, size_t> labels;                  // label -> position of first insn after LABEL
    int loop_depth = 0;
    int inline_depth = 0;
    std::string err;
    int max_temp = 0;

    void line(const std::string& s) {
        for (int i = 0; i < indent; i++) o << "  ";
        o << s << "\n";
    }

    std::string const_ref(const Src& s) {
        uint32_t n = s.num + (s.type == R_CONST2 ? 2048 : s.type == R_CONST3 ? 4096 : s.type == R_CONST4 ? 6144 : 0);
        if (s.rel) {
            std::string idx = s.rel_type == R_LOOP ? "aL" : std::string("a0.") + kComp[s.rel_comp];
            return "C[clamp(" + idx + " + " + std::to_string(n) + ", 0, 255)]";
        }
        if (defs.count(n)) return "d" + std::to_string(n);
        return "C[" + std::to_string(n) + "]";
    }

    std::string reg(const Src& s) {
        switch (s.type) {
            case R_TEMP: max_temp = std::max(max_temp, (int)s.num + 1); return "r[" + std::to_string(s.num) + "]";
            case R_INPUT: return "v[" + std::to_string(s.num) + "]";
            case R_CONST: case R_CONST2: case R_CONST3: case R_CONST4: return const_ref(s);
            case R_ADDR: return info.pixel ? "t[" + std::to_string(s.num) + "]" : "float4(a0)";
            case R_CONSTINT:
                if (defis.count(s.num)) {
                    auto& v = defis[s.num];
                    return "float4(int4(" + std::to_string((int32_t)v[0]) + "," + std::to_string((int32_t)v[1]) + "," +
                           std::to_string((int32_t)v[2]) + "," + std::to_string((int32_t)v[3]) + "))";
                }
                return "float4(K.i[" + std::to_string(s.num) + "])";
            case R_CONSTBOOL: return bool_ref(s.num);
            case R_LOOP: return "float4(float(aL))";
            case R_MISC: return s.num == 0 ? "vpos" : "vface";
            case R_PREDICATE: return "float4(p0)";
            default: return "float4(0)";
        }
    }

    std::string bool_ref(uint32_t n) {
        if (defbs.count(n)) return defbs[n] ? "true" : "false";
        return "(K.b[" + std::to_string(n) + "] != 0)";
    }

    std::string src(const Src& s) {
        std::string v = reg(s);
        if (s.swz != 0xE4) v = "(" + v + ")." + swz_str(s.swz);
        switch (s.mod) {
            case 0: return v;
            case 1: return "(-" + v + ")";
            case 2: return "(" + v + " - 0.5)";
            case 3: return "(-(" + v + " - 0.5))";
            case 4: return "(2.0 * " + v + " - 1.0)";
            case 5: return "(-(2.0 * " + v + " - 1.0))";
            case 6: return "(1.0 - " + v + ")";
            case 7: return "(2.0 * " + v + ")";
            case 8: return "(-2.0 * " + v + ")";
            case 9: return "(" + v + " / (" + v + ").z)";
            case 10: return "(" + v + " / (" + v + ").w)";
            case 11: return "abs(" + v + ")";
            case 12: return "(-abs(" + v + "))";
            default: return v;
        }
    }

    std::string dst_reg(const Dst& d) {
        switch (d.type) {
            case R_TEMP: max_temp = std::max(max_temp, (int)d.num + 1); return "r[" + std::to_string(d.num) + "]";
            case R_ADDR: return info.pixel ? "t[" + std::to_string(d.num) + "]" : "a0f";
            case R_RASTOUT: return "o[" + std::to_string(200 - 200 + 12 + d.num) + "]";  // o12..o14 legacy
            case R_ATTROUT: return "o[" + std::to_string(16 + d.num) + "]";
            case R_OUTPUT: return info.pixel ? "o[0]" : (info.major < 3 ? "o[" + std::to_string(20 + d.num) + "]"
                                                                        : "o[" + std::to_string(d.num) + "]");
            case R_COLOROUT: return "oc[" + std::to_string(d.num) + "]";
            case R_DEPTHOUT: return "odepth";
            case R_PREDICATE: return "p0";
            default: return "r_dummy";
        }
    }

    void assign(const Insn& in, const std::string& value, bool scalar = false) {
        const Dst& d = in.dst;
        std::string m = mask_str(d.mask);
        if (m.empty()) return;
        std::string val = scalar ? "float4(" + value + ")" : "(" + value + ")";
        if (d.shift) {
            int sh = (int)(d.shift & 0x7);
            bool neg = d.shift & 0x8;
            float f = neg ? 1.0f / (float)(1 << (16 - d.shift)) : (float)(1 << sh);
            if (neg) f = 1.0f / (float)(1 << (16 - (int)d.shift));
            char b[32];
            snprintf(b, sizeof b, "%.9g", f);
            val = "(" + val + " * " + b + ")";
        }
        if (d.mod & 1) val = "saturate(" + val + ")";
        std::string target = dst_reg(d);
        if (d.type == R_DEPTHOUT) {
            line(target + " = " + val + ".x;");
            return;
        }
        if (d.type == R_PREDICATE) {
            line("p0." + m + " = (" + val + "." + m + " != 0.0);");
            return;
        }
        if (d.type == R_ADDR && !info.pixel) {
            line("a0." + m + " = int4(floor(" + val + " + 0.5))." + m + ";");
            return;
        }
        if (in.predicated) {
            std::string p = "p0";
            if (in.pred.swz != 0xE4) p = "p0." + swz_str(in.pred.swz);
            std::string cond = "(" + p + ")." + m;
            if (in.pred.mod == 13) cond = "!" + cond;
            line(target + "." + m + " = select(" + target + "." + m + ", " + val + "." + m + ", " + cond + ");");
            return;
        }
        line(target + "." + m + " = " + val + "." + m + ";");
    }

    std::string scalar(const Src& s) { return "(" + src(s) + ").x"; }

    std::string cmp_op(uint32_t control) {
        switch (control) {
            case 1: return ">";
            case 2: return "==";
            case 3: return ">=";
            case 4: return "<";
            case 5: return "!=";
            case 6: return "<=";
            default: return "!=";
        }
    }

    std::string sampler_expr(const Insn& in, const std::string& coord, const std::string& extra, int samp) {
        TexType tt = info.sampler_type[samp & 15];
        std::string t = "tex" + std::to_string(samp), s = "smp" + std::to_string(samp);
        std::string uv = tt == TexType::Tex2D ? "(" + coord + ").xy" : "(" + coord + ").xyz";
        if (var.depth_samplers & (1u << samp)) {
            return "float4(" + t + ".sample(" + s + ", " + uv + extra + "))";
        }
        if (var.shadow_samplers & (1u << samp)) {
            // Hardware shadow-map lookup: compare against the coordinate's z.
            return "float4(" + t + ".sample_compare(" + s + ", (" + coord + ").xy, saturate((" + coord + ").z)" +
                   extra + "))";
        }
        return t + ".sample(" + s + ", " + uv + extra + ")";
    }

    void emit_tex(const Insn& in) {
        const Src& coord = in.src[0];
        const Src& samp = in.src[1];
        int sn = (int)samp.num;
        std::string c = src(coord);
        std::string e;
        if (in.op == TEXLDL) {
            e = sampler_expr(in, c, ", level((" + c + ").w)", sn);
        } else if (in.op == TEXLDD) {
            TexType tt = info.sampler_type[sn & 15];
            std::string g = tt == TexType::Tex2D ? "gradient2d((" + src(in.src[2]) + ").xy, (" + src(in.src[3]) + ").xy)"
                          : tt == TexType::Cube ? "gradientcube((" + src(in.src[2]) + ").xyz, (" + src(in.src[3]) + ").xyz)"
                                                : "gradient3d((" + src(in.src[2]) + ").xyz, (" + src(in.src[3]) + ").xyz)";
            e = sampler_expr(in, c, ", " + g, sn);
        } else if (in.control == 1) {  // texldp
            e = sampler_expr(in, "(" + c + " / (" + c + ").w)", "", sn);
        } else if (in.control == 2) {  // texldb
            e = sampler_expr(in, c, ", bias((" + c + ").w)", sn);
        } else {
            e = info.pixel ? sampler_expr(in, c, "", sn) : sampler_expr(in, c, ", level(0.0)", sn);
        }
        if (samp.swz != 0xE4) e = "(" + e + ")." + swz_str(samp.swz);
        assign(in, e);
    }

    bool emit_range(size_t start, bool main_body);

    bool emit(const Insn& in, Decoder& dec) {
        const Src* s = in.src;
        switch (in.op) {
            case NOP: case DCL: case DEF: case DEFI: case DEFB: break;
            case MOV: assign(in, src(s[0])); break;
            case ADD: assign(in, src(s[0]) + " + " + src(s[1])); break;
            case SUB: assign(in, src(s[0]) + " - " + src(s[1])); break;
            case MUL: assign(in, src(s[0]) + " * " + src(s[1])); break;
            case MAD: assign(in, "fma(" + src(s[0]) + ", " + src(s[1]) + ", " + src(s[2]) + ")"); break;
            case MIN: assign(in, "min(" + src(s[0]) + ", " + src(s[1]) + ")"); break;
            case MAX: assign(in, "max(" + src(s[0]) + ", " + src(s[1]) + ")"); break;
            case RCP: assign(in, "1.0 / " + scalar(s[0]), true); break;
            case RSQ: assign(in, "rsqrt(abs(" + scalar(s[0]) + "))", true); break;
            case DP3: assign(in, "dot((" + src(s[0]) + ").xyz, (" + src(s[1]) + ").xyz)", true); break;
            case DP4: assign(in, "dot(" + src(s[0]) + ", " + src(s[1]) + ")", true); break;
            case SLT: assign(in, "select(float4(0.0), float4(1.0), " + src(s[0]) + " < " + src(s[1]) + ")"); break;
            case SGE: assign(in, "select(float4(0.0), float4(1.0), " + src(s[0]) + " >= " + src(s[1]) + ")"); break;
            case EXP: case EXPP: assign(in, "exp2(" + scalar(s[0]) + ")", true); break;
            case LOG: case LOGP: assign(in, "log2(abs(" + scalar(s[0]) + "))", true); break;
            case POW: assign(in, "pow(abs(" + scalar(s[0]) + "), " + scalar(s[1]) + ")", true); break;
            case FRC: assign(in, "fract(" + src(s[0]) + ")"); break;
            case ABS: assign(in, "abs(" + src(s[0]) + ")"); break;
            case SGN: assign(in, "sign(" + src(s[0]) + ")"); break;
            case NRM: assign(in, "(" + src(s[0]) + ") * rsqrt(dot((" + src(s[0]) + ").xyz, (" + src(s[0]) + ").xyz))"); break;
            case CRS: assign(in, "float4(cross((" + src(s[0]) + ").xyz, (" + src(s[1]) + ").xyz), 0.0)"); break;
            case LRP: assign(in, "mix(" + src(s[2]) + ", " + src(s[1]) + ", " + src(s[0]) + ")"); break;
            case CMP: assign(in, "select(" + src(s[2]) + ", " + src(s[1]) + ", " + src(s[0]) + " >= 0.0)"); break;
            case CND: assign(in, "select(" + src(s[2]) + ", " + src(s[1]) + ", " + src(s[0]) + " > 0.5)"); break;
            case DP2ADD:
                assign(in, "dot((" + src(s[0]) + ").xy, (" + src(s[1]) + ").xy) + " + scalar(s[2]), true);
                break;
            case DSX: assign(in, "dfdx(" + src(s[0]) + ")"); break;
            case DSY: assign(in, "dfdy(" + src(s[0]) + ")"); break;
            case SINCOS: {
                std::string a = scalar(s[0]);
                assign(in, "float4(cos(" + a + "), sin(" + a + "), 0.0, 0.0)");
                break;
            }
            case LIT: {
                std::string v = src(s[0]);
                line("{ float4 l = " + v + "; float4 lr = float4(1.0, 0.0, 0.0, 1.0);");
                line("  if (l.x > 0.0) { lr.y = l.x; if (l.y > 0.0) lr.z = pow(l.y, clamp(l.w, -127.9961, 127.9961)); }");
                Insn copy = in;
                indent++;
                assign(copy, "lr");
                indent--;
                line("}");
                break;
            }
            case DST:
                assign(in, "float4(1.0, (" + src(s[0]) + ").y * (" + src(s[1]) + ").y, (" + src(s[0]) + ").z, (" +
                               src(s[1]) + ").w)");
                break;
            case M4x4: case M4x3: case M3x4: case M3x3: case M3x2: {
                int rows = in.op == M4x4 ? 4 : in.op == M4x3 ? 3 : in.op == M3x4 ? 4 : in.op == M3x3 ? 3 : 2;
                bool four = in.op == M4x4 || in.op == M4x3;
                std::string comps[4];
                for (int i = 0; i < rows; i++) {
                    Src row = s[1];
                    row.num += (uint32_t)i;
                    comps[i] = four ? "dot(" + src(s[0]) + ", " + src(row) + ")"
                                    : "dot((" + src(s[0]) + ").xyz, (" + src(row) + ").xyz)";
                }
                std::string v = "float4(";
                for (int i = 0; i < 4; i++) v += (i ? ", " : "") + (i < rows ? comps[i] : std::string("0.0"));
                v += ")";
                Insn masked = in;
                masked.dst.mask &= (1u << rows) - 1;
                assign(masked, v);
                break;
            }
            case MOVA: assign(in, src(s[0])); break;
            case TEXKILL: {
                std::string m = mask_str(in.dst.mask ? in.dst.mask : 0xF);
                Src as_src;
                as_src.type = in.dst.type;
                as_src.num = in.dst.num;
                line("if (any((" + reg(as_src) + ")." + m + " < 0.0)) discard_fragment();");
                break;
            }
            case TEX: case TEXLDL: case TEXLDD: emit_tex(in); break;
            case SETP: {
                std::string m = mask_str(in.dst.mask);
                line("p0." + m + " = (" + src(s[0]) + " " + cmp_op(in.control) + " " + src(s[1]) + ")." + m + ";");
                break;
            }
            case IF: line("if (" + (s[0].type == R_PREDICATE ? pred_ref(s[0]) : bool_ref(s[0].num)) + ") {"); indent++; break;
            case IFC: line("if (" + scalar(s[0]) + " " + cmp_op(in.control) + " " + scalar(s[1]) + ") {"); indent++; break;
            case ELSE: indent--; line("} else {"); indent++; break;
            case ENDIF: indent--; line("}"); break;
            case REP: {
                std::string cnt = s[0].type == R_CONSTINT && defis.count(s[0].num)
                                      ? std::to_string((int32_t)defis[s[0].num][0])
                                      : "K.i[" + std::to_string(s[0].num) + "].x";
                line("for (int rep" + std::to_string(loop_depth) + " = 0; rep" + std::to_string(loop_depth) + " < min(" +
                     cnt + ", 255); rep" + std::to_string(loop_depth) + "++) {");
                loop_depth++;
                indent++;
                break;
            }
            case LOOP: {
                const Src& ic = s[1];
                std::string iv = defis.count(ic.num) ? "int4(" + std::to_string((int32_t)defis[ic.num][0]) + ", " +
                                                           std::to_string((int32_t)defis[ic.num][1]) + ", " +
                                                           std::to_string((int32_t)defis[ic.num][2]) + ", 0)"
                                                     : "K.i[" + std::to_string(ic.num) + "]";
                std::string d = std::to_string(loop_depth);
                line("{ int aL_save" + d + " = aL; int4 lp" + d + " = " + iv + "; aL = lp" + d + ".y;");
                line("for (int it" + d + " = 0; it" + d + " < min(lp" + d + ".x, 255); it" + d + "++, aL += lp" + d + ".z) {");
                loop_depth++;
                indent++;
                break;
            }
            case ENDREP: loop_depth--; indent--; line("}"); break;
            case ENDLOOP: {
                loop_depth--;
                indent--;
                line("}");
                line("aL = aL_save" + std::to_string(loop_depth) + "; }");
                break;
            }
            case BREAK: line("break;"); break;
            case BREAKC: line("if (" + scalar(s[0]) + " " + cmp_op(in.control) + " " + scalar(s[1]) + ") break;"); break;
            case BREAKP: line("if (" + pred_ref(s[0]) + ") break;"); break;
            case CALL: case CALLNZ: {
                uint32_t lbl = s[0].num;
                if (!labels.count(lbl)) {
                    err = "call to unknown label";
                    return false;
                }
                if (inline_depth > 4) {
                    err = "call depth";
                    return false;
                }
                if (in.op == CALLNZ) {
                    line("if (" + (s[1].type == R_PREDICATE ? pred_ref(s[1]) : bool_ref(s[1].num)) + ") {");
                } else {
                    line("{");
                }
                indent++;
                inline_depth++;
                Decoder sub = dec;
                sub.pos = labels[lbl];
                if (!emit_range(labels[lbl], false)) return false;
                inline_depth--;
                indent--;
                line("}");
                break;
            }
            default: {
                char b[64];
                snprintf(b, sizeof b, "unhandled opcode %u", in.op);
                err = b;
                return false;
            }
        }
        return true;
    }

    std::string pred_ref(const Src& s) {
        std::string r = std::string("p0.") + kComp[s.swz & 3];
        return s.mod == 13 ? "!" + r : r;
    }
};

bool Gen::emit_range(size_t start, bool main_body) {
    Decoder dec{code, words};
    dec.major = info.major;
    dec.minor = info.minor;
    dec.pixel = info.pixel;
    dec.pos = start;
    Insn in;
    while (dec.next(&in)) {
        if (in.op == RET || in.op == LABEL) return true;  // end of main or of a subroutine
        if (!emit(in, dec)) return false;
    }
    (void)main_body;
    if (!dec.err.empty()) {
        err = dec.err;
        return false;
    }
    return true;
}

}  // namespace

std::string to_msl(const uint32_t* code, size_t words, const ShaderInfo& info, const Variant& var) {
    Gen g{code, words, info, var};
    // First pass: defs and labels.
    {
        Decoder d{code, words};
        d.major = info.major;
        d.minor = info.minor;
        d.pixel = info.pixel;
        Insn in;
        while (d.next(&in)) {
            if (in.op == DEF) {
                uint32_t n = in.dst.num + (in.dst.type == R_CONST2 ? 2048 : in.dst.type == R_CONST3 ? 4096 : 0);
                g.defs[n] = {in.extra[0], in.extra[1], in.extra[2], in.extra[3]};
            } else if (in.op == DEFI) {
                g.defis[in.dst.num] = {in.extra[0], in.extra[1], in.extra[2], in.extra[3]};
            } else if (in.op == DEFB) {
                g.defbs[in.dst.num] = in.extra[0];
            } else if (in.op == LABEL) {
                g.labels[in.src[0].num] = d.pos;
            }
        }
    }
    // Body (into a separate stream so we know temp counts before writing declarations).
    std::ostringstream body;
    std::swap(g.o, body);
    g.indent = 1;
    bool ok = g.emit_range(1, true);
    std::swap(g.o, body);
    if (!ok) return "#error " + g.err + "\n";

    std::ostringstream& o = g.o;
    o << "#include <metal_stdlib>\nusing namespace metal;\n";
    o << "struct Consts { float4 c[256]; int4 i[16]; int b[16]; };\n";
    o << "struct Aux { float4 pixel_offset; float4 alpha_ref; };\n";
    std::string defs;
    for (auto& kv : g.defs)
        defs += "  const float4 d" + std::to_string(kv.first) + " = float4(" + fnum(kv.second[0]) + ", " +
                fnum(kv.second[1]) + ", " + fnum(kv.second[2]) + ", " + fnum(kv.second[3]) + ");\n";
    std::string const_alias = "  constant float4* C = K.c;\n";
    if (info.relative_consts && !g.defs.empty()) {
        // Relative addressing must see def'd values too: copy and patch.
        const_alias = "  float4 C[256]; for (int k = 0; k < 256; k++) C[k] = K.c[k];\n";
        for (auto& kv : g.defs) const_alias += "  C[" + std::to_string(kv.first) + "] = d" + std::to_string(kv.first) + ";\n";
    }
    int ntemp = std::max(g.max_temp, 1);
    std::string regs = "  float4 r[" + std::to_string(ntemp) + "]; for (int k = 0; k < " + std::to_string(ntemp) +
                       "; k++) r[k] = float4(0.0);\n  int4 a0 = int4(0); int aL = 0; bool4 p0 = bool4(false); float4 r_dummy;\n";

    std::string samplers;
    for (int i = 0; i < 16; i++) {
        if (!(info.samplers_used & (1u << i))) continue;
        TexType tt = info.sampler_type[i];
        int slot = i;
        std::string ty = ((var.shadow_samplers | var.depth_samplers) & (1u << i)) ? "depth2d<float>"
                       : tt == TexType::Cube ? "texturecube<float>" : tt == TexType::Volume ? "texture3d<float>" : "texture2d<float>";
        samplers += ", " + ty + " tex" + std::to_string(i) + " [[texture(" + std::to_string(slot) + ")]], sampler smp" +
                    std::to_string(i) + " [[sampler(" + std::to_string(slot) + ")]]";
    }

    if (!info.pixel) {
        o << "struct VIn {\n";
        for (auto& in : info.inputs) o << "  float4 v" << (int)in.reg << " [[attribute(" << (int)in.reg << ")]];\n";
        o << "};\nstruct VOut {\n  float4 pos [[position]];\n";
        bool has_psize = false;
        for (auto& out : info.outputs) {
            if (out.usage == POSITION && out.index == 0) continue;
            if (out.usage == PSIZE) { has_psize = true; continue; }
            o << "  float4 " << semantic_name(out.usage, out.index) << " [[user(" << semantic_name(out.usage, out.index) << ")]];\n";
        }
        for (uint16_t ex : var.extra_vs_outputs)
            o << "  float4 " << semantic_name((uint8_t)(ex >> 8), (uint8_t)ex) << " [[user("
              << semantic_name((uint8_t)(ex >> 8), (uint8_t)ex) << ")]];\n";
        if (has_psize) o << "  float psize [[point_size]];\n";
        o << "};\n";
        o << "vertex VOut vs_main(VIn vin [[stage_in]], constant Consts& K [[buffer(16)]], constant Aux& X [[buffer(17)]]"
          << samplers << ") {\n";
        o << defs << const_alias << regs;
        int nin = 0;
        for (auto& in : info.inputs) nin = std::max(nin, (int)in.reg + 1);
        o << "  float4 v[" << std::max(nin, 1) << "];\n";
        for (auto& in : info.inputs) o << "  v[" << (int)in.reg << "] = vin.v" << (int)in.reg << ";\n";
        o << "  float4 o[32]; for (int k = 0; k < 32; k++) o[k] = float4(0.0); o[12] = float4(0.0, 0.0, 0.0, 1.0);\n";
        o << body.str();
        o << "  VOut out;\n";
        // Position: SM3 o# with POSITION0 usage, or legacy oPos (o[12]).
        std::string pos = "o[12]";
        for (auto& out : info.outputs)
            if (out.usage == POSITION && out.index == 0) pos = info.major >= 3 ? "o[" + std::to_string(out.reg) + "]" : "o[12]";
        o << "  out.pos = " << pos << ";\n";
        o << "  out.pos.xy += X.pixel_offset.xy * out.pos.w;\n";
        for (auto& out : info.outputs) {
            if (out.usage == POSITION && out.index == 0) continue;
            std::string srcreg;
            if (info.major >= 3) srcreg = "o[" + std::to_string(out.reg) + "]";
            else if (out.reg == 201) srcreg = "o[13]";
            else if (out.reg == 202) srcreg = "o[14]";
            else if (out.reg >= 220) srcreg = "o[" + std::to_string(20 + out.reg - 220) + "]";
            else if (out.reg >= 210) srcreg = "o[" + std::to_string(16 + out.reg - 210) + "]";
            if (out.usage == PSIZE) o << "  out.psize = " << srcreg << ".x;\n";
            else o << "  out." << semantic_name(out.usage, out.index) << " = " << srcreg << ";\n";
        }
        for (uint16_t ex : var.extra_vs_outputs)
            o << "  out." << semantic_name((uint8_t)(ex >> 8), (uint8_t)ex) << " = float4(0.0);\n";
        o << "  return out;\n}\n";
    } else {
        o << "struct PIn {\n  float4 pos [[position]];\n  bool face [[front_facing]];\n";
        for (auto& in : info.inputs) {
            if (in.usage == POSITION && info.major >= 3) continue;
            o << "  float4 " << semantic_name(in.usage, in.index) << " [[user(" << semantic_name(in.usage, in.index) << ")]];\n";
        }
        o << "};\nstruct POut {\n";
        for (int i = 0; i < 4; i++)
            if (info.color_outputs & (1u << i)) o << "  float4 c" << i << " [[color(" << i << ")]];\n";
        if (info.writes_depth) o << "  float depth [[depth(any)]];\n";
        if (!info.color_outputs && !info.writes_depth) o << "  float4 c0 [[color(0)]];\n";
        o << "};\n";
        o << "fragment POut ps_main(PIn pin [[stage_in]], constant Consts& K [[buffer(0)]], constant Aux& X [[buffer(1)]]"
          << samplers << ") {\n";
        o << defs << const_alias << regs;
        o << "  float4 v[16]; float4 t[16]; for (int k = 0; k < 16; k++) { v[k] = float4(0.0); t[k] = float4(0.0); }\n";
        for (auto& in : info.inputs) {
            if (in.usage == POSITION && info.major >= 3) {
                o << "  v[" << (int)in.reg << "] = float4(pin.pos.xy - 0.5, pin.pos.z, pin.pos.w);\n";
                continue;
            }
            std::string target = in.reg >= 100 ? "t[" + std::to_string(in.reg - 100) + "]" : "v[" + std::to_string(in.reg) + "]";
            o << "  " << target << " = pin." << semantic_name(in.usage, in.index) << ";\n";
        }
        o << "  float4 vpos = float4(pin.pos.xy - 0.5, 0.0, 0.0);\n";
        o << "  float4 vface = float4(pin.face ? 1.0 : -1.0);\n";
        o << "  float4 oc[4]; for (int k = 0; k < 4; k++) oc[k] = float4(0.0); float odepth = pin.pos.z;\n";
        o << "  float4 o[1];\n";
        if (info.major < 2) o << "  // ps_1_x: result is r0\n";
        o << body.str();
        if (info.major < 2) o << "  oc[0] = r[0];\n";
        // Alpha test (fixed-function state that still applies to SM3 pixel shaders).
        if (var.alpha_func != 8) {
            static const char* ops[] = {"false", "false", "<", "==", "<=", ">", "!=", ">="};
            if (var.alpha_func == 1) o << "  discard_fragment();\n";
            else if (var.alpha_func < 8) o << "  if (!(oc[0].w " << ops[var.alpha_func] << " X.alpha_ref.x)) discard_fragment();\n";
        }
        o << "  POut out;\n";
        for (int i = 0; i < 4; i++)
            if (info.color_outputs & (1u << i)) o << "  out.c" << i << " = oc[" << i << "];\n";
        if (!info.color_outputs && !info.writes_depth) o << "  out.c0 = oc[0];\n";
        if (info.writes_depth) o << "  out.depth = odepth;\n";
        o << "  return out;\n}\n";
    }
    return o.str();
}

}  // namespace sm3
