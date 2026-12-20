#include "raylib.h"
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

// ============================================================================
//  RAY-32 VIRTUAL CPU ARCHITECTURE & MEMORY MAP
// ============================================================================
constexpr uint32_t MEM_SIZE = 512 * 1024;
constexpr uint32_t ROM_BASE = 0x000000u;
constexpr uint32_t RAM_BASE = 0x010000u;
constexpr uint32_t STACK_TOP = 0x01FFFCu;
constexpr uint32_t VRAM_BASE = 0x020000u;
constexpr int      VRAM_W = 160;
constexpr int      VRAM_H = 120;
constexpr uint32_t MMIO_BASE = 0x040000u;

// MMIO Offsets from MMIO_BASE (0x040000)
constexpr int32_t MMIO_TIME_MS = 0x00;
constexpr int32_t MMIO_FRAME = 0x04;
constexpr int32_t MMIO_KEYS = 0x08; // bit0:U 1:D 2:L 3:R 4:A 5:B 6:START 7:HOME
constexpr int32_t MMIO_KEYS_EDGE = 0x0C;
constexpr int32_t MMIO_RAND = 0x10;
constexpr int32_t MMIO_MOUSE_X = 0x14;
constexpr int32_t MMIO_MOUSE_Y = 0x18;
constexpr int32_t MMIO_MOUSE_BTN = 0x1C; // bit0:held, bit1:just_pressed
constexpr int32_t MMIO_BEEP = 0x20; // write: (ms << 16) | freq_hz
constexpr int32_t MMIO_HOME_REQ = 0x24; // read: 1 if bezel HOME pressed (clears on read)

enum Reg : uint32_t {
    R0 = 0, R1, R2, R3, R4, R5, R6, R7,
    R8, R9, R10, R11,
    R_VRAM = 12,
    R_GP = 13,
    R_MMIO = 14,
    R_SP = 15
};

constexpr uint32_t FLAG_Z = (1u << 0);
constexpr uint32_t FLAG_N = (1u << 1);
constexpr uint32_t FLAG_C = (1u << 2);
constexpr uint32_t FLAG_V = (1u << 3);

enum Opcode : uint32_t {
    OP_NOP = 0, OP_HALT, OP_VSYNC,
    OP_MOV, OP_LDI, OP_LDIH,
    OP_ADD, OP_ADDI, OP_SUB, OP_SUBI, OP_MUL, OP_MULI, OP_DIV, OP_MOD,
    OP_AND, OP_ANDI, OP_OR, OP_ORI, OP_XOR, OP_XORI,
    OP_SHL, OP_SHLI, OP_SHR, OP_SHRI, OP_SAR, OP_SARI,
    OP_CMP, OP_CMPI,
    OP_JMP, OP_BEQ, OP_BNE, OP_BLT, OP_BGE, OP_BLE, OP_BGT, OP_CALL, OP_RET,
    OP_LD32, OP_ST32, OP_LD8, OP_ST8, OP_PUSH, OP_POP,
    OP_COUNT
};

constexpr uint32_t vcol(uint8_t r, uint8_t g, uint8_t b) {
    return 0xFF000000u | (static_cast<uint32_t>(b) << 16)
        | (static_cast<uint32_t>(g) << 8)
        | static_cast<uint32_t>(r);
}

// ============================================================================
//  PROCEDURAL AUDIO SYNTHESIZER (Retro Beeps via MMIO_BEEP)
// ============================================================================
static std::atomic<uint32_t> g_beep_freq{ 0 };
static std::atomic<int32_t>  g_beep_samples{ 0 };
static std::atomic<bool>     g_muted{ false };
static float                 g_beep_phase = 0.0f;

static void AudioStreamCb(void* bufferData, unsigned int frames) {
    auto* out = static_cast<int16_t*>(bufferData);
    for (unsigned int i = 0; i < frames; i++) {
        int32_t left = g_beep_samples.load(std::memory_order_relaxed);
        if (left > 0 && !g_muted.load(std::memory_order_relaxed)) {
            uint32_t freq = g_beep_freq.load(std::memory_order_relaxed);
            g_beep_phase += static_cast<float>(freq) / 22050.0f;
            if (g_beep_phase >= 1.0f) g_beep_phase -= 1.0f;
            float env = (left < 350) ? (static_cast<float>(left) / 350.0f) : 1.0f;
            out[i] = static_cast<int16_t>((g_beep_phase < 0.5f ? 2800.0f : -2800.0f) * env);
            g_beep_samples.fetch_sub(1, std::memory_order_relaxed);
        }
        else {
            out[i] = 0;
            if (left > 0) g_beep_samples.fetch_sub(1, std::memory_order_relaxed);
        }
    }
}

// ============================================================================
//  CPU32 EMULATOR CORE
// ============================================================================
static inline int32_t sign_ext18(uint32_t v) {
    v &= 0x3FFFFu;
    if (v & 0x20000u) v |= 0xFFFC0000u;
    return static_cast<int32_t>(v);
}

static inline int32_t sign_ext26(uint32_t v) {
    v &= 0x03FFFFFFu;
    if (v & 0x02000000u) v |= 0xFC000000u;
    return static_cast<int32_t>(v);
}

struct CPU32 {
    std::array<uint32_t, 16> r{};
    std::array<uint32_t, 16> prev_r{};
    uint32_t pc = 0;
    uint32_t flags = 0;
    bool halted = false;
    bool vsync_wait = false;
    uint64_t total_cycles = 0;
    uint32_t last_frame_cycles = 0;
    uint32_t rng_state = 0xCAFEBABEu;

    // Host -> MMIO inputs
    uint32_t mmio_time_ms = 0;
    uint32_t mmio_frame = 0;
    uint32_t mmio_keys = 0;
    uint32_t mmio_keys_edge = 0;
    int32_t  mmio_mouse_x = -1;
    int32_t  mmio_mouse_y = -1;
    uint32_t mmio_mouse_btn = 0;
    uint32_t mmio_home_req = 0;

    std::vector<uint8_t> mem;

    CPU32() : mem(MEM_SIZE, 0) {}

    void reset() {
        r.fill(0);
        prev_r.fill(0);
        r[R_VRAM] = VRAM_BASE;
        r[R_GP] = RAM_BASE;
        r[R_MMIO] = MMIO_BASE;
        r[R_SP] = STACK_TOP;
        pc = ROM_BASE;
        flags = 0;
        halted = false;
        vsync_wait = false;
        total_cycles = 0;
        last_frame_cycles = 0;
        rng_state = 0xCAFEBABEu;
        std::fill(mem.begin() + RAM_BASE, mem.end(), 0);
    }

    uint32_t next_rand() {
        uint32_t x = rng_state;
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        rng_state = x ? x : 0x12345678u;
        return rng_state;
    }

    uint32_t read32(uint32_t addr) {
        if (addr >= MMIO_BASE && addr < MMIO_BASE + 0x100) {
            switch (static_cast<int32_t>(addr - MMIO_BASE)) {
            case MMIO_TIME_MS:   return mmio_time_ms;
            case MMIO_FRAME:     return mmio_frame;
            case MMIO_KEYS:      return mmio_keys;
            case MMIO_KEYS_EDGE: return mmio_keys_edge;
            case MMIO_RAND:      return next_rand();
            case MMIO_MOUSE_X:   return static_cast<uint32_t>(mmio_mouse_x);
            case MMIO_MOUSE_Y:   return static_cast<uint32_t>(mmio_mouse_y);
            case MMIO_MOUSE_BTN: return mmio_mouse_btn;
            case MMIO_HOME_REQ: {
                uint32_t v = mmio_home_req;
                mmio_home_req = 0;
                return v;
            }
            default: return 0;
            }
        }
        if (addr + 3 >= MEM_SIZE) return 0;
        return static_cast<uint32_t>(mem[addr])
            | (static_cast<uint32_t>(mem[addr + 1]) << 8)
            | (static_cast<uint32_t>(mem[addr + 2]) << 16)
            | (static_cast<uint32_t>(mem[addr + 3]) << 24);
    }

    void write32(uint32_t addr, uint32_t val) {
        if (addr >= MMIO_BASE && addr < MMIO_BASE + 0x100) {
            if (static_cast<int32_t>(addr - MMIO_BASE) == MMIO_BEEP) {
                uint32_t freq = val & 0xFFFFu;
                uint32_t ms = (val >> 16) & 0xFFFFu;
                if (freq >= 40 && freq <= 6000 && ms > 0 && ms <= 1500) {
                    g_beep_freq.store(freq, std::memory_order_relaxed);
                    g_beep_samples.store(static_cast<int32_t>((ms * 22050u) / 1000u), std::memory_order_relaxed);
                }
            }
            return;
        }
        if (addr + 3 >= MEM_SIZE) return;
        mem[addr + 0] = static_cast<uint8_t>(val & 0xFFu);
        mem[addr + 1] = static_cast<uint8_t>((val >> 8) & 0xFFu);
        mem[addr + 2] = static_cast<uint8_t>((val >> 16) & 0xFFu);
        mem[addr + 3] = static_cast<uint8_t>((val >> 24) & 0xFFu);
    }

    uint8_t read8(uint32_t addr) const {
        return (addr < MEM_SIZE) ? mem[addr] : 0;
    }

    void write8(uint32_t addr, uint8_t val) {
        if (addr < MEM_SIZE && addr < MMIO_BASE) mem[addr] = val;
    }

    void set_cmp_flags(uint32_t a, uint32_t b) {
        uint32_t res = a - b;
        uint32_t f = 0;
        if (res == 0) f |= FLAG_Z;
        if (res & 0x80000000u) f |= FLAG_N;
        if (a >= b) f |= FLAG_C;
        if (((a ^ b) & (a ^ res)) & 0x80000000u) f |= FLAG_V;
        flags = f;
    }

    void step() {
        if (halted) return;
        uint32_t instr = read32(pc);
        pc += 4;
        total_cycles++;

        uint32_t op = (instr >> 26) & 0x3Fu;
        uint32_t rd = (instr >> 22) & 0x0Fu;
        uint32_t rs1 = (instr >> 18) & 0x0Fu;
        uint32_t rs2 = (instr >> 14) & 0x0Fu;
        int32_t  imm = sign_ext18(instr);
        uint32_t uimm = instr & 0x3FFFFu;
        int32_t  off = sign_ext26(instr);

        switch (op) {
        case OP_NOP:   break;
        case OP_HALT:  halted = true; break;
        case OP_VSYNC: vsync_wait = true; break;
        case OP_MOV:   r[rd] = r[rs1]; break;
        case OP_LDI:   r[rd] = static_cast<uint32_t>(imm); break;
        case OP_LDIH:  r[rd] = (uimm & 0xFFFFu) << 16; break;
        case OP_ADD:   r[rd] = r[rs1] + r[rs2]; break;
        case OP_ADDI:  r[rd] = r[rs1] + static_cast<uint32_t>(imm); break;
        case OP_SUB:   r[rd] = r[rs1] - r[rs2]; break;
        case OP_SUBI:  r[rd] = r[rs1] - static_cast<uint32_t>(imm); break;
        case OP_MUL:   r[rd] = static_cast<uint32_t>(static_cast<int32_t>(r[rs1]) * static_cast<int32_t>(r[rs2])); break;
        case OP_MULI:  r[rd] = static_cast<uint32_t>(static_cast<int32_t>(r[rs1]) * imm); break;
        case OP_DIV: {
            int32_t a = static_cast<int32_t>(r[rs1]), b = static_cast<int32_t>(r[rs2]);
            r[rd] = (b == 0 || (a == INT32_MIN && b == -1)) ? 0 : static_cast<uint32_t>(a / b);
            break;
        }
        case OP_MOD: {
            int32_t a = static_cast<int32_t>(r[rs1]), b = static_cast<int32_t>(r[rs2]);
            r[rd] = (b == 0 || (a == INT32_MIN && b == -1)) ? 0 : static_cast<uint32_t>(a % b);
            break;
        }
        case OP_AND:   r[rd] = r[rs1] & r[rs2]; break;
        case OP_ANDI:  r[rd] = r[rs1] & uimm; break;
        case OP_OR:    r[rd] = r[rs1] | r[rs2]; break;
        case OP_ORI:   r[rd] = r[rs1] | uimm; break;
        case OP_XOR:   r[rd] = r[rs1] ^ r[rs2]; break;
        case OP_XORI:  r[rd] = r[rs1] ^ uimm; break;
        case OP_SHL:   r[rd] = r[rs1] << (r[rs2] & 31u); break;
        case OP_SHLI:  r[rd] = r[rs1] << (uimm & 31u); break;
        case OP_SHR:   r[rd] = r[rs1] >> (r[rs2] & 31u); break;
        case OP_SHRI:  r[rd] = r[rs1] >> (uimm & 31u); break;
        case OP_SAR:   r[rd] = static_cast<uint32_t>(static_cast<int32_t>(r[rs1]) >> (r[rs2] & 31u)); break;
        case OP_SARI:  r[rd] = static_cast<uint32_t>(static_cast<int32_t>(r[rs1]) >> (uimm & 31u)); break;
        case OP_CMP:   set_cmp_flags(r[rs1], r[rs2]); break;
        case OP_CMPI:  set_cmp_flags(r[rs1], static_cast<uint32_t>(imm)); break;
        case OP_JMP:   pc = static_cast<uint32_t>(static_cast<int32_t>(pc) + off); break;
        case OP_BEQ:   if (flags & FLAG_Z) pc = static_cast<uint32_t>(static_cast<int32_t>(pc) + off); break;
        case OP_BNE:   if (!(flags & FLAG_Z)) pc = static_cast<uint32_t>(static_cast<int32_t>(pc) + off); break;
        case OP_BLT:   if (((flags & FLAG_N) != 0) != ((flags & FLAG_V) != 0)) pc = static_cast<uint32_t>(static_cast<int32_t>(pc) + off); break;
        case OP_BGE:   if (((flags & FLAG_N) != 0) == ((flags & FLAG_V) != 0)) pc = static_cast<uint32_t>(static_cast<int32_t>(pc) + off); break;
        case OP_BLE:   if ((flags & FLAG_Z) || (((flags & FLAG_N) != 0) != ((flags & FLAG_V) != 0))) pc = static_cast<uint32_t>(static_cast<int32_t>(pc) + off); break;
        case OP_BGT:   if (!(flags & FLAG_Z) && (((flags & FLAG_N) != 0) == ((flags & FLAG_V) != 0))) pc = static_cast<uint32_t>(static_cast<int32_t>(pc) + off); break;
        case OP_CALL:
            r[R_SP] -= 4;
            write32(r[R_SP], pc);
            pc = static_cast<uint32_t>(static_cast<int32_t>(pc) + off);
            break;
        case OP_RET:
            pc = read32(r[R_SP]);
            r[R_SP] += 4;
            break;
        case OP_LD32:  r[rd] = read32(static_cast<uint32_t>(static_cast<int32_t>(r[rs1]) + imm)); break;
        case OP_ST32:  write32(static_cast<uint32_t>(static_cast<int32_t>(r[rs1]) + imm), r[rd]); break;
        case OP_LD8:   r[rd] = read8(static_cast<uint32_t>(static_cast<int32_t>(r[rs1]) + imm)); break;
        case OP_ST8:   write8(static_cast<uint32_t>(static_cast<int32_t>(r[rs1]) + imm), static_cast<uint8_t>(r[rd] & 0xFFu)); break;
        case OP_PUSH:
            r[R_SP] -= 4;
            write32(r[R_SP], r[rd]);
            break;
        case OP_POP:
            r[rd] = read32(r[R_SP]);
            r[R_SP] += 4;
            break;
        default: halted = true; break;
        }
    }
};

// ============================================================================
//  DISASSEMBLER
// ============================================================================
static const char* reg_name(uint32_t r) {
    static constexpr const char* names[16] = {
        "R0","R1","R2","R3","R4","R5","R6","R7",
        "R8","R9","R10","R11","VRAM","GP","MMIO","SP"
    };
    return names[r & 15u];
}

static std::string disasm_instr(uint32_t addr, uint32_t instr) {
    static constexpr const char* op_names[OP_COUNT] = {
        "NOP", "HALT", "VSYNC", "MOV", "LDI", "LDIH",
        "ADD", "ADDI", "SUB", "SUBI", "MUL", "MULI", "DIV", "MOD",
        "AND", "ANDI", "OR", "ORI", "XOR", "XORI",
        "SHL", "SHLI", "SHR", "SHRI", "SAR", "SARI",
        "CMP", "CMPI",
        "JMP", "BEQ", "BNE", "BLT", "BGE", "BLE", "BGT", "CALL", "RET",
        "LD32", "ST32", "LD8", "ST8", "PUSH", "POP"
    };

    uint32_t op = (instr >> 26) & 0x3Fu;
    uint32_t rd = (instr >> 22) & 0x0Fu;
    uint32_t rs1 = (instr >> 18) & 0x0Fu;
    uint32_t rs2 = (instr >> 14) & 0x0Fu;
    int32_t  imm = sign_ext18(instr);
    uint32_t uimm = instr & 0x3FFFFu;
    int32_t  off = sign_ext26(instr);

    char buf[64];
    if (op >= OP_COUNT) {
        std::snprintf(buf, sizeof(buf), "DATA 0x%08X", instr);
        return buf;
    }
    const char* m = op_names[op];
    switch (op) {
    case OP_NOP: case OP_HALT: case OP_VSYNC: case OP_RET:
        std::snprintf(buf, sizeof(buf), "%s", m); break;
    case OP_MOV:
        std::snprintf(buf, sizeof(buf), "%s %s, %s", m, reg_name(rd), reg_name(rs1)); break;
    case OP_LDI:
        std::snprintf(buf, sizeof(buf), "%s %s, %d", m, reg_name(rd), imm); break;
    case OP_LDIH:
        std::snprintf(buf, sizeof(buf), "%s %s, 0x%X", m, reg_name(rd), uimm & 0xFFFFu); break;
    case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV: case OP_MOD:
    case OP_AND: case OP_OR:  case OP_XOR: case OP_SHL: case OP_SHR: case OP_SAR:
        std::snprintf(buf, sizeof(buf), "%s %s, %s, %s", m, reg_name(rd), reg_name(rs1), reg_name(rs2)); break;
    case OP_ADDI: case OP_SUBI: case OP_MULI:
        std::snprintf(buf, sizeof(buf), "%s %s, %s, %d", m, reg_name(rd), reg_name(rs1), imm); break;
    case OP_ANDI: case OP_ORI: case OP_XORI: case OP_SHLI: case OP_SHRI: case OP_SARI:
        std::snprintf(buf, sizeof(buf), "%s %s, %s, 0x%X", m, reg_name(rd), reg_name(rs1), uimm); break;
    case OP_CMP:
        std::snprintf(buf, sizeof(buf), "%s %s, %s", m, reg_name(rs1), reg_name(rs2)); break;
    case OP_CMPI:
        std::snprintf(buf, sizeof(buf), "%s %s, %d", m, reg_name(rs1), imm); break;
    case OP_JMP: case OP_BEQ: case OP_BNE: case OP_BLT: case OP_BGE:
    case OP_BLE: case OP_BGT: case OP_CALL:
        std::snprintf(buf, sizeof(buf), "%s 0x%05X", m, static_cast<uint32_t>(static_cast<int32_t>(addr + 4) + off)); break;
    case OP_LD32: case OP_LD8:
        std::snprintf(buf, sizeof(buf), "%s %s, [%s%+d]", m, reg_name(rd), reg_name(rs1), imm); break;
    case OP_ST32: case OP_ST8:
        std::snprintf(buf, sizeof(buf), "%s [%s%+d], %s", m, reg_name(rs1), imm, reg_name(rd)); break;
    case OP_PUSH: case OP_POP:
        std::snprintf(buf, sizeof(buf), "%s %s", m, reg_name(rd)); break;
    default:
        std::snprintf(buf, sizeof(buf), "%s", m); break;
    }
    return buf;
}

// ============================================================================
//  2-PASS C++ IN-MEMORY ASSEMBLER
// ============================================================================
class Assembler {
public:
    explicit Assembler(std::vector<uint8_t>& mem) : rom_(mem) {}

    uint32_t pc() const { return pc_; }

    void emit32(uint32_t w) {
        if (pc_ + 4 >= RAM_BASE) { std::fprintf(stderr, "ROM overflow!\n"); return; }
        rom_[pc_ + 0] = static_cast<uint8_t>(w & 0xFFu);
        rom_[pc_ + 1] = static_cast<uint8_t>((w >> 8) & 0xFFu);
        rom_[pc_ + 2] = static_cast<uint8_t>((w >> 16) & 0xFFu);
        rom_[pc_ + 3] = static_cast<uint8_t>((w >> 24) & 0xFFu);
        pc_ += 4;
    }

    void emit_str(const char* s) {
        size_t len = std::strlen(s) + 1;
        size_t padded = (len + 3u) & ~3u;
        for (size_t i = 0; i < padded; i++) {
            rom_[pc_++] = (i < len) ? static_cast<uint8_t>(s[i]) : 0;
        }
    }

    void label(const std::string& name) { labels_[name] = pc_; }

    void r(Opcode op, uint32_t rd, uint32_t rs1, uint32_t rs2) {
        emit32((static_cast<uint32_t>(op) << 26) | ((rd & 15u) << 22) | ((rs1 & 15u) << 18) | ((rs2 & 15u) << 14));
    }

    void i(Opcode op, uint32_t rd, uint32_t rs1, int32_t imm18) {
        emit32((static_cast<uint32_t>(op) << 26) | ((rd & 15u) << 22) | ((rs1 & 15u) << 18) | (static_cast<uint32_t>(imm18) & 0x3FFFFu));
    }

    void j(Opcode op, const std::string& target) {
        fixups_.push_back({ target, pc_, FixKind::Branch26 });
        emit32(static_cast<uint32_t>(op) << 26);
    }

    void la(uint32_t rd, const std::string& target) {
        fixups_.push_back({ target, pc_, FixKind::Imm18Addr });
        i(OP_LDI, rd, 0, 0);
    }

    void load32(uint32_t rd, uint32_t val) {
        auto sv = static_cast<int32_t>(val);
        if (sv >= -131072 && sv <= 131071) {
            i(OP_LDI, rd, 0, sv);
        }
        else {
            i(OP_LDIH, rd, 0, static_cast<int32_t>((val >> 16) & 0xFFFFu));
            if (val & 0xFFFFu) i(OP_ORI, rd, rd, static_cast<int32_t>(val & 0xFFFFu));
        }
    }

    void beep(uint32_t freq, uint32_t ms) {
        load32(R0, (ms << 16) | freq);
        i(OP_ST32, R0, R_MMIO, MMIO_BEEP);
    }

    void text(int x, int y, const std::string& str_lbl, uint32_t col, int scale) {
        load32(R0, static_cast<uint32_t>(x));
        load32(R1, static_cast<uint32_t>(y));
        la(R2, str_lbl);
        load32(R3, col);
        load32(R4, static_cast<uint32_t>(scale));
        j(OP_CALL, "fn_draw_text");
    }

    void rect(int x, int y, int w, int h, uint32_t col) {
        load32(R0, static_cast<uint32_t>(x));
        load32(R1, static_cast<uint32_t>(y));
        load32(R2, static_cast<uint32_t>(w));
        load32(R3, static_cast<uint32_t>(h));
        load32(R4, col);
        j(OP_CALL, "fn_fill_rect");
    }

    void resolve() {
        for (const auto& f : fixups_) {
            auto it = labels_.find(f.label);
            if (it == labels_.end()) {
                std::fprintf(stderr, "ASM ERROR: Unresolved label '%s'\n", f.label.c_str());
                continue;
            }
            uint32_t target = it->second;
            uint32_t idx = f.instr_addr;
            uint32_t w = static_cast<uint32_t>(rom_[idx])
                | (static_cast<uint32_t>(rom_[idx + 1]) << 8)
                | (static_cast<uint32_t>(rom_[idx + 2]) << 16)
                | (static_cast<uint32_t>(rom_[idx + 3]) << 24);
            if (f.kind == FixKind::Branch26) {
                int32_t off = static_cast<int32_t>(target) - static_cast<int32_t>(idx + 4);
                w = (w & 0xFC000000u) | (static_cast<uint32_t>(off) & 0x03FFFFFFu);
            }
            else {
                w = (w & 0xFFFC0000u) | (target & 0x3FFFFu);
            }
            rom_[idx + 0] = static_cast<uint8_t>(w & 0xFFu);
            rom_[idx + 1] = static_cast<uint8_t>((w >> 8) & 0xFFu);
            rom_[idx + 2] = static_cast<uint8_t>((w >> 16) & 0xFFu);
            rom_[idx + 3] = static_cast<uint8_t>((w >> 24) & 0xFFu);
        }
    }

private:
    enum class FixKind { Branch26, Imm18Addr };
    struct Fixup { std::string label; uint32_t instr_addr; FixKind kind; };

    std::vector<uint8_t>& rom_;
    uint32_t pc_ = 0;
    std::unordered_map<std::string, uint32_t> labels_;
    std::vector<Fixup> fixups_;
};

#define LBL(name)       a.label(name)
#define VSYNC()         a.r(OP_VSYNC, 0, 0, 0)
#define MOV(d, s)       a.r(OP_MOV, (d), (s), 0)
#define LDI(d, v)       a.load32((d), static_cast<uint32_t>(v))
#define LA(d, lbl)      a.la((d), (lbl))
#define ADD(d, s1, s2)  a.r(OP_ADD, (d), (s1), (s2))
#define ADDI(d, s1, im) a.i(OP_ADDI, (d), (s1), (im))
#define SUB(d, s1, s2)  a.r(OP_SUB, (d), (s1), (s2))
#define SUBI(d, s1, im) a.i(OP_SUBI, (d), (s1), (im))
#define MUL(d, s1, s2)  a.r(OP_MUL, (d), (s1), (s2))
#define MULI(d, s1, im) a.i(OP_MULI, (d), (s1), (im))
#define DIV(d, s1, s2)  a.r(OP_DIV, (d), (s1), (s2))
#define MOD(d, s1, s2)  a.r(OP_MOD, (d), (s1), (s2))
#define AND(d, s1, s2)  a.r(OP_AND, (d), (s1), (s2))
#define ANDI(d, s1, im) a.i(OP_ANDI, (d), (s1), (im))
#define SHLI(d, s1, im) a.i(OP_SHLI, (d), (s1), (im))
#define SHRI(d, s1, im) a.i(OP_SHRI, (d), (s1), (im))
#define SARI(d, s1, im) a.i(OP_SARI, (d), (s1), (im))
#define CMP(s1, s2)     a.r(OP_CMP, 0, (s1), (s2))
#define CMPI(s1, im)    a.i(OP_CMPI, 0, (s1), (im))
#define JMP(lbl)        a.j(OP_JMP, (lbl))
#define BEQ(lbl)        a.j(OP_BEQ, (lbl))
#define BNE(lbl)        a.j(OP_BNE, (lbl))
#define BLT(lbl)        a.j(OP_BLT, (lbl))
#define BGE(lbl)        a.j(OP_BGE, (lbl))
#define BLE(lbl)        a.j(OP_BLE, (lbl))
#define BGT(lbl)        a.j(OP_BGT, (lbl))
#define CALL(lbl)       a.j(OP_CALL, (lbl))
#define RET()           a.r(OP_RET, 0, 0, 0)
#define LD32(d, b, off) a.i(OP_LD32, (d), (b), (off))
#define ST32(s, b, off) a.i(OP_ST32, (s), (b), (off))
#define LD8(d, b, off)  a.i(OP_LD8, (d), (b), (off))
#define PUSH(r)         a.i(OP_PUSH, (r), 0, 0)
#define POP(r)          a.i(OP_POP, (r), 0, 0)

// ============================================================================
//  RAM VARIABLE LAYOUT (Relative to R_GP = 0x010000)
// ============================================================================
constexpr int32_t VAR_APP = 0x0000; // 0=Boot, 1=Home, 2=Plasma, 3=Starblitz, 4=Snake
constexpr int32_t VAR_TICK = 0x0004;
constexpr int32_t VAR_HOME_SEL = 0x0008;
constexpr int32_t VAR_BOOT_TIMER = 0x000C;

// Starblitz
constexpr int32_t VAR_SB_PX = 0x0020;
constexpr int32_t VAR_SB_LIVES = 0x0024;
constexpr int32_t VAR_SB_SCORE = 0x0028;
constexpr int32_t VAR_SB_BEST = 0x002C;
constexpr int32_t VAR_SB_WAVE = 0x0030;
constexpr int32_t VAR_SB_OVER = 0x0034;
constexpr int32_t VAR_SB_CD = 0x0038;
constexpr int32_t VAR_SB_EX_DIR = 0x003C;
constexpr int32_t VAR_SB_EX_TMR = 0x0040;
constexpr int32_t VAR_SB_ALIVE_N = 0x0044;
constexpr int32_t VAR_SB_FLASH = 0x0048;
constexpr int32_t ARR_PBUL = 0x0100;
constexpr int32_t SB_MAX_PBUL = 6;
constexpr int32_t ARR_ENEMY = 0x0180;
constexpr int32_t SB_MAX_ENEMY = 12;
constexpr int32_t ARR_EBUL = 0x0240;
constexpr int32_t SB_MAX_EBUL = 4;
constexpr int32_t ARR_PART = 0x0280;
constexpr int32_t SB_MAX_PART = 16;

// Stars
constexpr int32_t ARR_STAR = 0x0400;
constexpr int32_t MAX_STAR = 24;

// Snake
constexpr int32_t VAR_SN_LEN = 0x0600;
constexpr int32_t VAR_SN_DIR = 0x0604;
constexpr int32_t VAR_SN_NDIR = 0x0608;
constexpr int32_t VAR_SN_FX = 0x060C;
constexpr int32_t VAR_SN_FY = 0x0610;
constexpr int32_t VAR_SN_SCORE = 0x0614;
constexpr int32_t VAR_SN_BEST = 0x0618;
constexpr int32_t VAR_SN_OVER = 0x061C;
constexpr int32_t VAR_SN_TMR = 0x0620;
constexpr int32_t VAR_SN_SPD = 0x0624;
constexpr int32_t ARR_SN_BODY = 0x0700;
constexpr int32_t SN_MAX_LEN = 128;

static uint32_t pack3x5(const char* r0, const char* r1, const char* r2, const char* r3, const char* r4) {
    const char* rows[5] = { r0, r1, r2, r3, r4 };
    uint32_t val = 0;
    for (int r = 0; r < 5; r++) {
        for (int c = 0; c < 3; c++) {
            val <<= 1;
            if (rows[r][c] == '#') val |= 1u;
        }
    }
    return val;
}

// ============================================================================
//  BUILD FIRMWARE ROM (BIOS + RAY-OS + PLASMA FX + STARBLITZ + NEON SNAKE)
// ============================================================================
static uint32_t build_firmware_rom(std::vector<uint8_t>& mem) {
    Assembler a(mem);

    // Bootstrap Entry (0x000000)
    LDI(R0, 0);
    ST32(R0, R_GP, VAR_APP);
    ST32(R0, R_GP, VAR_TICK);
    ST32(R0, R_GP, VAR_HOME_SEL);
    ST32(R0, R_GP, VAR_BOOT_TIMER);
    ST32(R0, R_GP, VAR_SB_BEST);
    ST32(R0, R_GP, VAR_SN_BEST);

    CALL("fn_init_stars");
    a.beep(523, 80);

    // Main OS Dispatch Loop
    LBL("main_loop");
    LD32(R0, R_GP, VAR_TICK);
    ADDI(R0, R0, 1);
    ST32(R0, R_GP, VAR_TICK);

    LD32(R0, R_MMIO, MMIO_HOME_REQ);
    CMPI(R0, 0);
    BNE("go_home_chk");
    LD32(R0, R_MMIO, MMIO_KEYS_EDGE);
    ANDI(R0, R0, 0x80);
    CMPI(R0, 0);
    BEQ("dispatch_app");

    LBL("go_home_chk");
    LD32(R0, R_GP, VAR_APP);
    CMPI(R0, 1);
    BLE("dispatch_app");
    LDI(R0, 1);
    ST32(R0, R_GP, VAR_APP);
    a.beep(440, 50);

    LBL("dispatch_app");
    LD32(R0, R_GP, VAR_APP);
    CMPI(R0, 0); BEQ("run_boot");
    CMPI(R0, 1); BEQ("run_home");
    CMPI(R0, 2); BEQ("run_plasma");
    CMPI(R0, 3); BEQ("run_starblitz");
    CMPI(R0, 4); BEQ("run_snake");

    LBL("end_frame");
    VSYNC();
    JMP("main_loop");

    // ------------------------------------------------------------------------
    // APP 0: BIOS BOOT SEQUENCE
    // ------------------------------------------------------------------------
    LBL("run_boot");
    LDI(R0, vcol(6, 10, 18));
    CALL("fn_clear_screen");

    a.rect(8, 8, 144, 104, vcol(12, 18, 30));
    a.rect(10, 10, 140, 100, vcol(6, 10, 18));
    a.text(16, 16, "s_bios_title", vcol(56, 189, 248), 1);
    a.text(16, 26, "s_bios_cpu", vcol(148, 163, 184), 1);
    a.text(16, 36, "s_bios_ram", vcol(74, 222, 128), 1);
    a.text(16, 46, "s_bios_vram", vcol(167, 139, 250), 1);
    a.text(16, 62, "s_bios_boot", vcol(248, 250, 252), 1);

    a.rect(16, 76, 128, 10, vcol(30, 41, 59));
    LD32(R5, R_GP, VAR_BOOT_TIMER);
    ADDI(R5, R5, 1);
    ST32(R5, R_GP, VAR_BOOT_TIMER);

    MULI(R2, R5, 2);
    CMPI(R2, 124);
    BLE("boot_w_ok");
    LDI(R2, 124);
    LBL("boot_w_ok");
    LDI(R0, 18); LDI(R1, 78); LDI(R3, 6); LDI(R4, vcol(34, 211, 238));
    CALL("fn_fill_rect");

    CMPI(R5, 45);
    BNE("boot_chk_done");
    a.beep(784, 90);

    LBL("boot_chk_done");
    CMPI(R5, 70);
    BLT("end_frame");
    LDI(R0, 1);
    ST32(R0, R_GP, VAR_APP);
    a.beep(1046, 80);
    JMP("end_frame");

    // ------------------------------------------------------------------------
    // APP 1: RAY-OS MOBILE/DESKTOP HOME SCREEN
    // ------------------------------------------------------------------------
    LBL("run_home");
    LDI(R0, vcol(10, 14, 24));
    CALL("fn_clear_screen");
    CALL("fn_update_draw_stars");

    LDI(R5, 86);
    LBL("home_grid_y");
    LDI(R0, 0); MOV(R1, R5); LDI(R2, 160); LDI(R3, 1); LDI(R4, vcol(24, 38, 66));
    CALL("fn_fill_rect");
    ADDI(R5, R5, 8);
    CMPI(R5, 120);
    BLT("home_grid_y");

    // Top Status Bar
    a.rect(0, 0, 160, 12, vcol(17, 24, 39));
    a.rect(0, 12, 160, 1, vcol(56, 189, 248));
    a.text(4, 3, "s_rayos", vcol(56, 189, 248), 1);

    // Live MM:SS clock
    LD32(R6, R_MMIO, MMIO_TIME_MS);
    LDI(R7, 1000); DIV(R6, R6, R7);
    LDI(R7, 60);   DIV(R8, R6, R7); MOD(R9, R6, R7);
    LDI(R7, 10);
    DIV(R2, R8, R7); MOD(R2, R2, R7); ADDI(R2, R2, '0');
    LDI(R0, 68); LDI(R1, 3); LDI(R3, vcol(226, 232, 240)); LDI(R4, 1); CALL("fn_draw_char");
    MOD(R2, R8, R7); ADDI(R2, R2, '0');
    LDI(R0, 72); LDI(R1, 3); LDI(R3, vcol(226, 232, 240)); LDI(R4, 1); CALL("fn_draw_char");
    LDI(R2, ':');
    LDI(R0, 76); LDI(R1, 3); LDI(R3, vcol(56, 189, 248)); LDI(R4, 1); CALL("fn_draw_char");
    DIV(R2, R9, R7); ADDI(R2, R2, '0');
    LDI(R0, 80); LDI(R1, 3); LDI(R3, vcol(226, 232, 240)); LDI(R4, 1); CALL("fn_draw_char");
    MOD(R2, R9, R7); ADDI(R2, R2, '0');
    LDI(R0, 84); LDI(R1, 3); LDI(R3, vcol(226, 232, 240)); LDI(R4, 1); CALL("fn_draw_char");

    // Signal + Battery
    a.rect(130, 7, 2, 3, vcol(56, 189, 248));
    a.rect(133, 5, 2, 5, vcol(56, 189, 248));
    a.rect(136, 3, 2, 7, vcol(56, 189, 248));
    a.rect(142, 3, 12, 6, vcol(148, 163, 184));
    a.rect(154, 5, 2, 2, vcol(148, 163, 184));
    a.rect(143, 4, 10, 4, vcol(74, 222, 128));

    a.text(24, 18, "s_select_app", vcol(226, 232, 240), 1);

    // Input (D-pad / Mouse Click)
    LD32(R5, R_GP, VAR_HOME_SEL);
    LD32(R6, R_MMIO, MMIO_KEYS_EDGE);

    ANDI(R7, R6, 0x04); CMPI(R7, 0); BEQ("hm_chk_r");
    SUBI(R5, R5, 1); CMPI(R5, 0); BGE("hm_snd"); LDI(R5, 2); JMP("hm_snd");

    LBL("hm_chk_r");
    ANDI(R7, R6, 0x08); CMPI(R7, 0); BEQ("hm_chk_mouse");
    ADDI(R5, R5, 1); CMPI(R5, 3); BLT("hm_snd"); LDI(R5, 0);

    LBL("hm_snd");
    ST32(R5, R_GP, VAR_HOME_SEL);
    a.beep(620, 30);

    LBL("hm_chk_mouse");
    LD32(R7, R_MMIO, MMIO_MOUSE_X);
    LD32(R8, R_MMIO, MMIO_MOUSE_Y);
    CMPI(R8, 32); BLT("hm_chk_launch");
    CMPI(R8, 88); BGT("hm_chk_launch");

    CMPI(R7, 8);   BLT("hm_chk_launch");
    CMPI(R7, 52);  BGT("hm_m_c1");
    LDI(R5, 0); JMP("hm_m_hit");
    LBL("hm_m_c1");
    CMPI(R7, 58);  BLT("hm_chk_launch");
    CMPI(R7, 102); BGT("hm_m_c2");
    LDI(R5, 1); JMP("hm_m_hit");
    LBL("hm_m_c2");
    CMPI(R7, 108); BLT("hm_chk_launch");
    CMPI(R7, 152); BGT("hm_chk_launch");
    LDI(R5, 2);

    LBL("hm_m_hit");
    ST32(R5, R_GP, VAR_HOME_SEL);
    LD32(R10, R_MMIO, MMIO_MOUSE_BTN);
    ANDI(R10, R10, 0x02);
    CMPI(R10, 0); BNE("hm_do_launch");

    LBL("hm_chk_launch");
    LD32(R6, R_MMIO, MMIO_KEYS_EDGE);
    ANDI(R7, R6, 0x50);
    CMPI(R7, 0); BEQ("hm_draw_cards");

    LBL("hm_do_launch");
    a.beep(920, 70);
    CMPI(R5, 0); BEQ("launch_plasma");
    CMPI(R5, 1); BEQ("launch_starblitz");
    JMP("launch_snake");

    LBL("launch_plasma");
    LDI(R0, 2); ST32(R0, R_GP, VAR_APP); JMP("end_frame");

    LBL("launch_starblitz");
    CALL("fn_sb_init");
    LDI(R0, 3); ST32(R0, R_GP, VAR_APP); JMP("end_frame");

    LBL("launch_snake");
    CALL("fn_sn_init");
    LDI(R0, 4); ST32(R0, R_GP, VAR_APP); JMP("end_frame");

    // Draw App Cards
    LBL("hm_draw_cards");
    LD32(R6, R_GP, VAR_TICK); ANDI(R6, R6, 16);
    LDI(R11, vcol(56, 189, 248));
    CMPI(R6, 0); BEQ("hm_col_ok");
    LDI(R11, vcol(250, 204, 21));
    LBL("hm_col_ok");

    // Card 0: Plasma
    CMPI(R5, 0); BNE("hm_c0_norm");
    LDI(R0, 7); LDI(R1, 31); LDI(R2, 46); LDI(R3, 56); MOV(R4, R11); CALL("fn_fill_rect");
    LBL("hm_c0_norm");
    a.rect(9, 33, 42, 52, vcol(22, 30, 50));
    a.rect(15, 39, 30, 26, vcol(45, 20, 80));
    a.rect(18, 42, 24, 20, vcol(192, 38, 211));
    a.rect(22, 45, 16, 14, vcol(56, 189, 248));
    a.rect(26, 48, 8, 8, vcol(250, 204, 21));
    a.text(18, 72, "s_app_plasma", vcol(248, 250, 252), 1);

    // Card 1: Starblitz
    CMPI(R5, 1); BNE("hm_c1_norm");
    LDI(R0, 57); LDI(R1, 31); LDI(R2, 46); LDI(R3, 56); MOV(R4, R11); CALL("fn_fill_rect");
    LBL("hm_c1_norm");
    a.rect(59, 33, 42, 52, vcol(22, 30, 50));
    a.rect(65, 39, 30, 26, vcol(10, 15, 32));
    a.rect(74, 42, 12, 5, vcol(244, 63, 94));
    a.rect(76, 44, 2, 2, vcol(255, 255, 255));
    a.rect(82, 44, 2, 2, vcol(255, 255, 255));
    a.rect(79, 50, 2, 5, vcol(250, 204, 21));
    a.rect(75, 58, 10, 4, vcol(56, 189, 248));
    a.rect(79, 55, 2, 3, vcol(226, 232, 240));
    a.text(70, 72, "s_app_blitz", vcol(248, 250, 252), 1);

    // Card 2: Snake
    CMPI(R5, 2); BNE("hm_c2_norm");
    LDI(R0, 107); LDI(R1, 31); LDI(R2, 46); LDI(R3, 56); MOV(R4, R11); CALL("fn_fill_rect");
    LBL("hm_c2_norm");
    a.rect(109, 33, 42, 52, vcol(22, 30, 50));
    a.rect(115, 39, 30, 26, vcol(8, 28, 24));
    a.rect(119, 54, 14, 5, vcol(34, 197, 94));
    a.rect(128, 45, 5, 14, vcol(74, 222, 128));
    a.rect(133, 45, 6, 5, vcol(134, 239, 172));
    a.rect(121, 44, 4, 4, vcol(244, 63, 94));
    a.text(120, 72, "s_app_snake", vcol(248, 250, 252), 1);

    a.rect(10, 96, 140, 16, vcol(15, 23, 42));
    CMPI(R5, 0); BEQ("hm_desc0");
    CMPI(R5, 1); BEQ("hm_desc1");
    a.text(16, 101, "s_desc_snake", vcol(74, 222, 128), 1); JMP("end_frame");
    LBL("hm_desc0");
    a.text(16, 101, "s_desc_plasma", vcol(192, 132, 252), 1); JMP("end_frame");
    LBL("hm_desc1");
    a.text(16, 101, "s_desc_blitz", vcol(56, 189, 248), 1); JMP("end_frame");

    // ------------------------------------------------------------------------
    // APP 2: PLASMA FX (60 FPS VCPU Demoscene Shader)
    // ------------------------------------------------------------------------
    LBL("run_plasma");
    LD32(R0, R_MMIO, MMIO_KEYS_EDGE);
    ANDI(R0, R0, 0x20);
    CMPI(R0, 0); BEQ("pl_render");
    LDI(R0, 1); ST32(R0, R_GP, VAR_APP);
    a.beep(440, 40);
    JMP("end_frame");

    LBL("pl_render");
    LA(R8, "sin_table");
    LA(R9, "plasma_palette");
    LD32(R10, R_GP, VAR_TICK);
    MOV(R11, R_VRAM);

    LDI(R1, 0);
    LBL("pl_y_loop");
    MULI(R2, R1, 4); MULI(R3, R10, 3); SUB(R2, R2, R3);
    ANDI(R2, R2, 255); SHLI(R2, R2, 2); ADD(R2, R8, R2); LD32(R6, R2, 0);

    LDI(R0, 0);
    LBL("pl_x_loop");
    MULI(R2, R0, 3); SHLI(R3, R10, 1); ADD(R2, R2, R3);
    ANDI(R2, R2, 255); SHLI(R2, R2, 2); ADD(R2, R8, R2); LD32(R5, R2, 0);

    ADD(R2, R0, R1); SHLI(R2, R2, 1); ADD(R2, R2, R10);
    ANDI(R2, R2, 255); SHLI(R2, R2, 2); ADD(R2, R8, R2); LD32(R7, R2, 0);

    ADD(R2, R5, R6); ADD(R2, R2, R7); SHLI(R3, R10, 1); ADD(R2, R2, R3);
    SARI(R2, R2, 3); ANDI(R2, R2, 63); SHLI(R2, R2, 2); ADD(R2, R9, R2);
    LD32(R4, R2, 0);

    ST32(R4, R11, 0); ST32(R4, R11, 4);
    ST32(R4, R11, 640); ST32(R4, R11, 644);
    ADDI(R11, R11, 8);

    ADDI(R0, R0, 1); CMPI(R0, 80); BLT("pl_x_loop");
    ADDI(R11, R11, 640);
    ADDI(R1, R1, 1); CMPI(R1, 60); BLT("pl_y_loop");

    CALL("fn_update_draw_stars");

    LD32(R5, R_GP, VAR_TICK);
    LA(R8, "sin_table");
    MULI(R6, R5, 3); ANDI(R6, R6, 255); SHLI(R6, R6, 2); ADD(R6, R8, R6); LD32(R6, R6, 0);
    SARI(R6, R6, 2); ADDI(R6, R6, 48);
    MULI(R7, R5, 4); ANDI(R7, R7, 255); SHLI(R7, R7, 2); ADD(R7, R8, R7); LD32(R7, R7, 0);
    SARI(R7, R7, 3); ADDI(R7, R7, 46);

    MOV(R0, R6); MOV(R1, R7); LDI(R2, 66); LDI(R3, 22); LDI(R4, vcol(255, 255, 255)); CALL("fn_fill_rect");
    ADDI(R0, R6, 1); ADDI(R1, R7, 1); LDI(R2, 64); LDI(R3, 20); LDI(R4, vcol(10, 15, 30)); CALL("fn_fill_rect");
    ADDI(R0, R6, 7); ADDI(R1, R7, 6); LA(R2, "s_plasma_logo"); LDI(R3, vcol(56, 189, 248)); LDI(R4, 2); CALL("fn_draw_text");

    a.rect(0, 108, 160, 12, vcol(8, 12, 22));
    a.text(6, 111, "s_plasma_hud", vcol(226, 232, 240), 1);
    JMP("end_frame");

    // ------------------------------------------------------------------------
    // APP 3: STARBLITZ 32 (Playable Arcade Space Shooter)
    // ------------------------------------------------------------------------
    LBL("run_starblitz");
    LDI(R0, vcol(4, 7, 16));
    CALL("fn_clear_screen");
    CALL("fn_update_draw_stars");

    LD32(R0, R_GP, VAR_SB_OVER);
    CMPI(R0, 0); BNE("sb_gameover_state");

    LD32(R5, R_GP, VAR_SB_PX);
    LD32(R6, R_MMIO, MMIO_KEYS);
    ANDI(R7, R6, 0x04); CMPI(R7, 0); BEQ("sb_chk_r");
    SUBI(R5, R5, 2); CMPI(R5, 10); BGE("sb_chk_r"); LDI(R5, 10);
    LBL("sb_chk_r");
    ANDI(R7, R6, 0x08); CMPI(R7, 0); BEQ("sb_save_px");
    ADDI(R5, R5, 2); CMPI(R5, 149); BLE("sb_save_px"); LDI(R5, 149);
    LBL("sb_save_px");
    ST32(R5, R_GP, VAR_SB_PX);

    LD32(R7, R_GP, VAR_SB_CD);
    CMPI(R7, 0); BLE("sb_cd_zero");
    SUBI(R7, R7, 1); ST32(R7, R_GP, VAR_SB_CD);
    JMP("sb_update_pbul");
    LBL("sb_cd_zero");
    ANDI(R7, R6, 0x11); CMPI(R7, 0); BEQ("sb_update_pbul");
    LDI(R8, 0);
    LBL("sb_find_pbul");
    MULI(R9, R8, 12); ADDI(R9, R9, ARR_PBUL); ADD(R9, R_GP, R9);
    LD32(R10, R9, 0); CMPI(R10, 0); BEQ("sb_spawn_pbul");
    ADDI(R8, R8, 1); CMPI(R8, SB_MAX_PBUL); BLT("sb_find_pbul");
    JMP("sb_update_pbul");
    LBL("sb_spawn_pbul");
    LDI(R10, 1); ST32(R10, R9, 0);
    ST32(R5, R9, 4);
    LDI(R10, 104); ST32(R10, R9, 8);
    LDI(R10, 9); ST32(R10, R_GP, VAR_SB_CD);
    a.beep(1100, 35);

    LBL("sb_update_pbul");
    LDI(R8, 0);
    LBL("sb_pbul_loop");
    MULI(R9, R8, 12); ADDI(R9, R9, ARR_PBUL); ADD(R9, R_GP, R9);
    LD32(R10, R9, 0); CMPI(R10, 0); BEQ("sb_pbul_next");
    LD32(R5, R9, 4); LD32(R6, R9, 8);
    SUBI(R6, R6, 3);
    CMPI(R6, 12); BGE("sb_pbul_alive");
    LDI(R10, 0); ST32(R10, R9, 0); JMP("sb_pbul_next");
    LBL("sb_pbul_alive");
    ST32(R6, R9, 8);

    LDI(R7, 0);
    LBL("sb_hit_loop");
    MULI(R10, R7, 12); ADDI(R10, R10, ARR_ENEMY); ADD(R10, R_GP, R10);
    LD32(R11, R10, 0); CMPI(R11, 0); BEQ("sb_hit_next");
    LD32(R0, R10, 4); LD32(R1, R10, 8);
    SUBI(R2, R0, 1); CMP(R5, R2); BLT("sb_hit_next");
    ADDI(R2, R0, 12); CMP(R5, R2); BGT("sb_hit_next");
    CMP(R6, R1); BLT("sb_hit_next");
    ADDI(R2, R1, 8); CMP(R6, R2); BGT("sb_hit_next");

    LDI(R11, 0); ST32(R11, R9, 0); ST32(R11, R10, 0);
    LD32(R2, R_GP, VAR_SB_SCORE); ADDI(R2, R2, 10); ST32(R2, R_GP, VAR_SB_SCORE);
    LD32(R3, R_GP, VAR_SB_BEST); CMP(R2, R3); BLE("sb_no_best");
    ST32(R2, R_GP, VAR_SB_BEST);
    LBL("sb_no_best");
    LD32(R2, R_GP, VAR_SB_ALIVE_N); SUBI(R2, R2, 1); ST32(R2, R_GP, VAR_SB_ALIVE_N);
    ADDI(R0, R0, 6); ADDI(R1, R1, 4);
    CALL("fn_sb_spawn_exp");
    a.beep(240, 65);
    JMP("sb_pbul_next");

    LBL("sb_hit_next");
    ADDI(R7, R7, 1); CMPI(R7, SB_MAX_ENEMY); BLT("sb_hit_loop");

    MOV(R0, R5); MOV(R1, R6); LDI(R2, 2); LDI(R3, 5); LDI(R4, vcol(250, 204, 21));
    CALL("fn_fill_rect");

    LBL("sb_pbul_next");
    ADDI(R8, R8, 1); CMPI(R8, SB_MAX_PBUL); BLT("sb_pbul_loop");

    LD32(R0, R_GP, VAR_SB_ALIVE_N);
    CMPI(R0, 0); BGT("sb_march_enemies");
    LD32(R0, R_GP, VAR_SB_WAVE); ADDI(R0, R0, 1); ST32(R0, R_GP, VAR_SB_WAVE);
    CALL("fn_sb_spawn_wave");
    a.beep(780, 120);

    LBL("sb_march_enemies");
    LD32(R5, R_GP, VAR_SB_EX_TMR);
    ADDI(R5, R5, 1);
    LD32(R6, R_GP, VAR_SB_ALIVE_N);
    ADDI(R6, R6, 3);
    CMP(R5, R6); BLT("sb_save_etmr");
    LDI(R5, 0); ST32(R5, R_GP, VAR_SB_EX_TMR);

    LD32(R7, R_GP, VAR_SB_EX_DIR); MULI(R7, R7, 3);
    LDI(R8, 0); LDI(R9, 0);
    LBL("sb_emove_loop");
    MULI(R10, R9, 12); ADDI(R10, R10, ARR_ENEMY); ADD(R10, R_GP, R10);
    LD32(R11, R10, 0); CMPI(R11, 0); BEQ("sb_emove_next");
    LD32(R0, R10, 4); ADD(R0, R0, R7); ST32(R0, R10, 4);
    CMPI(R0, 8); BLT("sb_edge_hit");
    CMPI(R0, 140); BLE("sb_emove_next");
    LBL("sb_edge_hit");
    LDI(R8, 1);
    LBL("sb_emove_next");
    ADDI(R9, R9, 1); CMPI(R9, SB_MAX_ENEMY); BLT("sb_emove_loop");

    CMPI(R8, 0); BEQ("sb_spawn_ebomb");
    LD32(R7, R_GP, VAR_SB_EX_DIR); LDI(R0, 0); SUB(R7, R0, R7); ST32(R7, R_GP, VAR_SB_EX_DIR);
    LDI(R9, 0);
    LBL("sb_edrop_loop");
    MULI(R10, R9, 12); ADDI(R10, R10, ARR_ENEMY); ADD(R10, R_GP, R10);
    LD32(R11, R10, 0); CMPI(R11, 0); BEQ("sb_edrop_next");
    LD32(R1, R10, 8); ADDI(R1, R1, 5); ST32(R1, R10, 8);
    CMPI(R1, 98); BLT("sb_edrop_next");
    LDI(R0, 1); ST32(R0, R_GP, VAR_SB_OVER);
    LBL("sb_edrop_next");
    ADDI(R9, R9, 1); CMPI(R9, SB_MAX_ENEMY); BLT("sb_edrop_loop");
    JMP("sb_spawn_ebomb");

    LBL("sb_save_etmr");
    ST32(R5, R_GP, VAR_SB_EX_TMR);

    LBL("sb_spawn_ebomb");
    LD32(R0, R_MMIO, MMIO_RAND); SHRI(R0, R0, 1); LDI(R1, 24); MOD(R0, R0, R1);
    CMPI(R0, 0); BNE("sb_draw_enemies");
    LD32(R0, R_MMIO, MMIO_RAND); SHRI(R0, R0, 1); LDI(R1, SB_MAX_ENEMY); MOD(R0, R0, R1);
    MULI(R10, R0, 12); ADDI(R10, R10, ARR_ENEMY); ADD(R10, R_GP, R10);
    LD32(R11, R10, 0); CMPI(R11, 0); BEQ("sb_draw_enemies");
    LD32(R5, R10, 4); ADDI(R5, R5, 5);
    LD32(R6, R10, 8); ADDI(R6, R6, 8);
    LDI(R8, 0);
    LBL("sb_eb_slot");
    MULI(R9, R8, 12); ADDI(R9, R9, ARR_EBUL); ADD(R9, R_GP, R9);
    LD32(R11, R9, 0); CMPI(R11, 0); BEQ("sb_eb_set");
    ADDI(R8, R8, 1); CMPI(R8, SB_MAX_EBUL); BLT("sb_eb_slot");
    JMP("sb_draw_enemies");
    LBL("sb_eb_set");
    LDI(R11, 1); ST32(R11, R9, 0); ST32(R5, R9, 4); ST32(R6, R9, 8);

    LBL("sb_draw_enemies");
    LDI(R8, 0);
    LBL("sb_edraw_loop");
    MULI(R9, R8, 12); ADDI(R9, R9, ARR_ENEMY); ADD(R9, R_GP, R9);
    LD32(R10, R9, 0); CMPI(R10, 0); BEQ("sb_edraw_next");
    LD32(R5, R9, 4); LD32(R6, R9, 8);
    LDI(R4, vcol(244, 63, 94));
    CMPI(R8, 4); BLT("sb_ec_ok"); LDI(R4, vcol(192, 132, 252));
    CMPI(R8, 8); BLT("sb_ec_ok"); LDI(R4, vcol(34, 211, 238));
    LBL("sb_ec_ok");
    MOV(R0, R5); MOV(R1, R6); LDI(R2, 12); LDI(R3, 6); CALL("fn_fill_rect");
    ADDI(R0, R5, 2); ADDI(R1, R6, 2); LDI(R2, 2); LDI(R3, 2); LDI(R4, vcol(15, 23, 42)); CALL("fn_fill_rect");
    ADDI(R0, R5, 8); ADDI(R1, R6, 2); LDI(R2, 2); LDI(R3, 2); LDI(R4, vcol(15, 23, 42)); CALL("fn_fill_rect");
    LD32(R7, R_GP, VAR_TICK); ANDI(R7, R7, 16);
    CMPI(R7, 0); BEQ("sb_leg_a");
    ADDI(R0, R5, 1); ADDI(R1, R6, 6); LDI(R2, 2); LDI(R3, 2); LDI(R4, vcol(226, 232, 240)); CALL("fn_fill_rect");
    ADDI(R0, R5, 9); ADDI(R1, R6, 6); LDI(R2, 2); LDI(R3, 2); LDI(R4, vcol(226, 232, 240)); CALL("fn_fill_rect");
    JMP("sb_edraw_next");
    LBL("sb_leg_a");
    ADDI(R0, R5, 3); ADDI(R1, R6, 6); LDI(R2, 2); LDI(R3, 2); LDI(R4, vcol(226, 232, 240)); CALL("fn_fill_rect");
    ADDI(R0, R5, 7); ADDI(R1, R6, 6); LDI(R2, 2); LDI(R3, 2); LDI(R4, vcol(226, 232, 240)); CALL("fn_fill_rect");
    LBL("sb_edraw_next");
    ADDI(R8, R8, 1); CMPI(R8, SB_MAX_ENEMY); BLT("sb_edraw_loop");

    LD32(R7, R_GP, VAR_SB_PX);
    LDI(R8, 0);
    LBL("sb_ebul_loop");
    MULI(R9, R8, 12); ADDI(R9, R9, ARR_EBUL); ADD(R9, R_GP, R9);
    LD32(R10, R9, 0); CMPI(R10, 0); BEQ("sb_ebul_next");
    LD32(R5, R9, 4); LD32(R6, R9, 8);
    ADDI(R6, R6, 2);
    CMPI(R6, 118); BLE("sb_ebul_on");
    LDI(R10, 0); ST32(R10, R9, 0); JMP("sb_ebul_next");
    LBL("sb_ebul_on");
    ST32(R6, R9, 8);
    SUBI(R0, R7, 5); CMP(R5, R0); BLT("sb_ebul_draw");
    ADDI(R0, R7, 5); CMP(R5, R0); BGT("sb_ebul_draw");
    CMPI(R6, 105); BLT("sb_ebul_draw");
    CMPI(R6, 114); BGT("sb_ebul_draw");
    LDI(R10, 0); ST32(R10, R9, 0);
    LD32(R0, R_GP, VAR_SB_LIVES); SUBI(R0, R0, 1); ST32(R0, R_GP, VAR_SB_LIVES);
    LDI(R1, 14); ST32(R1, R_GP, VAR_SB_FLASH);
    MOV(R0, R7); LDI(R1, 108); CALL("fn_sb_spawn_exp");
    a.beep(110, 180);
    LD32(R0, R_GP, VAR_SB_LIVES); CMPI(R0, 0); BGT("sb_ebul_next");
    LDI(R0, 1); ST32(R0, R_GP, VAR_SB_OVER);
    JMP("sb_ebul_next");
    LBL("sb_ebul_draw");
    MOV(R0, R5); MOV(R1, R6); LDI(R2, 2); LDI(R3, 4); LDI(R4, vcol(251, 146, 60)); CALL("fn_fill_rect");
    LBL("sb_ebul_next");
    ADDI(R8, R8, 1); CMPI(R8, SB_MAX_EBUL); BLT("sb_ebul_loop");

    // Draw Player Ship
    LD32(R5, R_GP, VAR_SB_PX);
    LD32(R6, R_GP, VAR_SB_FLASH);
    LDI(R4, vcol(56, 189, 248));
    CMPI(R6, 0); BLE("sb_ship_col");
    SUBI(R6, R6, 1); ST32(R6, R_GP, VAR_SB_FLASH);
    ANDI(R7, R6, 2); CMPI(R7, 0); BEQ("sb_ship_col");
    LDI(R4, vcol(244, 63, 94));
    LBL("sb_ship_col");
    SUBI(R0, R5, 5); LDI(R1, 108); LDI(R2, 11); LDI(R3, 4); CALL("fn_fill_rect");
    SUBI(R0, R5, 2); LDI(R1, 105); LDI(R2, 5);  LDI(R3, 3); LDI(R4, vcol(226, 232, 240)); CALL("fn_fill_rect");
    SUBI(R0, R5, 3); LDI(R1, 112); LDI(R2, 2);  LDI(R3, 2); LDI(R4, vcol(250, 204, 21));  CALL("fn_fill_rect");
    ADDI(R0, R5, 2); LDI(R1, 112); LDI(R2, 2);  LDI(R3, 2); LDI(R4, vcol(250, 204, 21));  CALL("fn_fill_rect");

    CALL("fn_sb_update_parts");

    LBL("sb_draw_hud");
    a.rect(0, 0, 160, 11, vcol(15, 23, 42));
    a.text(4, 3, "s_score", vcol(148, 163, 184), 1);
    LDI(R0, 30); LDI(R1, 3); LD32(R2, R_GP, VAR_SB_SCORE); LDI(R3, vcol(250, 204, 21)); LDI(R4, 1); CALL("fn_draw_number");
    a.text(68, 3, "s_wave", vcol(148, 163, 184), 1);
    LDI(R0, 90); LDI(R1, 3); LD32(R2, R_GP, VAR_SB_WAVE); LDI(R3, vcol(56, 189, 248)); LDI(R4, 1); CALL("fn_draw_number");
    LD32(R5, R_GP, VAR_SB_LIVES);
    LDI(R6, 0);
    LBL("sb_life_loop");
    CMP(R6, R5); BGE("end_frame");
    MULI(R0, R6, 8); ADDI(R0, R0, 134);
    LDI(R1, 3); LDI(R2, 5); LDI(R3, 5); LDI(R4, vcol(74, 222, 128)); CALL("fn_fill_rect");
    ADDI(R6, R6, 1); JMP("sb_life_loop");

    LBL("sb_gameover_state");
    CALL("fn_sb_update_parts");
    a.rect(24, 36, 112, 48, vcol(15, 23, 42));
    a.rect(26, 38, 108, 44, vcol(30, 18, 36));
    a.text(44, 44, "s_gameover", vcol(244, 63, 94), 1);
    a.text(36, 56, "s_best", vcol(148, 163, 184), 1);
    LDI(R0, 64); LDI(R1, 56); LD32(R2, R_GP, VAR_SB_BEST); LDI(R3, vcol(250, 204, 21)); LDI(R4, 1); CALL("fn_draw_number");
    a.text(34, 70, "s_retry_hint", vcol(226, 232, 240), 1);

    LD32(R0, R_MMIO, MMIO_KEYS_EDGE);
    ANDI(R1, R0, 0x50); CMPI(R1, 0); BEQ("sb_go_chk_b");
    CALL("fn_sb_init"); a.beep(660, 60); JMP("sb_draw_hud");
    LBL("sb_go_chk_b");
    ANDI(R1, R0, 0x20); CMPI(R1, 0); BEQ("sb_draw_hud");
    LDI(R0, 1); ST32(R0, R_GP, VAR_APP); JMP("end_frame");

    // ------------------------------------------------------------------------
    // APP 4: NEON SNAKE 32
    // ------------------------------------------------------------------------
    LBL("run_snake");
    LDI(R0, vcol(7, 14, 18)); CALL("fn_clear_screen");
    a.rect(0, 13, 160, 107, vcol(20, 45, 55));
    a.rect(1, 14, 158, 105, vcol(6, 12, 16));

    a.rect(0, 0, 160, 13, vcol(15, 23, 42));
    a.text(4, 4, "s_score", vcol(148, 163, 184), 1);
    LDI(R0, 30); LDI(R1, 4); LD32(R2, R_GP, VAR_SN_SCORE); LDI(R3, vcol(74, 222, 128)); LDI(R4, 1); CALL("fn_draw_number");
    a.text(92, 4, "s_best", vcol(148, 163, 184), 1);
    LDI(R0, 118); LDI(R1, 4); LD32(R2, R_GP, VAR_SN_BEST); LDI(R3, vcol(250, 204, 21)); LDI(R4, 1); CALL("fn_draw_number");

    LD32(R0, R_GP, VAR_SN_OVER);
    CMPI(R0, 0); BNE("sn_draw_all");

    LD32(R5, R_GP, VAR_SN_DIR);
    LD32(R6, R_GP, VAR_SN_NDIR);
    LD32(R7, R_MMIO, MMIO_KEYS);

    ANDI(R0, R7, 0x08); CMPI(R0, 0); BEQ("sn_in_d"); CMPI(R5, 2); BEQ("sn_in_d"); LDI(R6, 0);
    LBL("sn_in_d");
    ANDI(R0, R7, 0x02); CMPI(R0, 0); BEQ("sn_in_l"); CMPI(R5, 3); BEQ("sn_in_l"); LDI(R6, 1);
    LBL("sn_in_l");
    ANDI(R0, R7, 0x04); CMPI(R0, 0); BEQ("sn_in_u"); CMPI(R5, 0); BEQ("sn_in_u"); LDI(R6, 2);
    LBL("sn_in_u");
    ANDI(R0, R7, 0x01); CMPI(R0, 0); BEQ("sn_save_nd"); CMPI(R5, 1); BEQ("sn_save_nd"); LDI(R6, 3);
    LBL("sn_save_nd");
    ST32(R6, R_GP, VAR_SN_NDIR);

    LD32(R0, R_GP, VAR_SN_TMR);
    ADDI(R0, R0, 1);
    LD32(R1, R_GP, VAR_SN_SPD);
    CMP(R0, R1); BLT("sn_save_tmr");
    LDI(R0, 0); ST32(R0, R_GP, VAR_SN_TMR);

    ST32(R6, R_GP, VAR_SN_DIR);
    LD32(R7, R_GP, ARR_SN_BODY + 0);
    LD32(R8, R_GP, ARR_SN_BODY + 4);
    CMPI(R6, 0); BNE("sn_d1"); ADDI(R7, R7, 1); JMP("sn_chk_wall");
    LBL("sn_d1");
    CMPI(R6, 1); BNE("sn_d2"); ADDI(R8, R8, 1); JMP("sn_chk_wall");
    LBL("sn_d2");
    CMPI(R6, 2); BNE("sn_d3"); SUBI(R7, R7, 1); JMP("sn_chk_wall");
    LBL("sn_d3");
    SUBI(R8, R8, 1);

    LBL("sn_chk_wall");
    CMPI(R7, 0); BLT("sn_die"); CMPI(R7, 20); BGE("sn_die");
    CMPI(R8, 0); BLT("sn_die"); CMPI(R8, 13); BGE("sn_die");

    LD32(R9, R_GP, VAR_SN_LEN); SUBI(R9, R9, 1);
    LDI(R10, 0);
    LBL("sn_self_loop");
    CMP(R10, R9); BGE("sn_chk_food");
    MULI(R11, R10, 8); ADDI(R11, R11, ARR_SN_BODY); ADD(R11, R_GP, R11);
    LD32(R0, R11, 0); LD32(R1, R11, 4);
    CMP(R0, R7); BNE("sn_self_next");
    CMP(R1, R8); BEQ("sn_die");
    LBL("sn_self_next");
    ADDI(R10, R10, 1); JMP("sn_self_loop");

    LBL("sn_chk_food");
    LD32(R0, R_GP, VAR_SN_FX); LD32(R1, R_GP, VAR_SN_FY);
    CMP(R7, R0); BNE("sn_move_body");
    CMP(R8, R1); BNE("sn_move_body");
    LD32(R9, R_GP, VAR_SN_LEN);
    CMPI(R9, SN_MAX_LEN); BGE("sn_ate_score");
    ADDI(R9, R9, 1); ST32(R9, R_GP, VAR_SN_LEN);
    LBL("sn_ate_score");
    LD32(R2, R_GP, VAR_SN_SCORE); ADDI(R2, R2, 10); ST32(R2, R_GP, VAR_SN_SCORE);
    LD32(R3, R_GP, VAR_SN_BEST); CMP(R2, R3); BLE("sn_nb");
    ST32(R2, R_GP, VAR_SN_BEST);
    LBL("sn_nb");
    LDI(R3, 30); MOD(R3, R2, R3); CMPI(R3, 0); BNE("sn_spawn_food");
    LD32(R3, R_GP, VAR_SN_SPD); CMPI(R3, 3); BLE("sn_spawn_food");
    SUBI(R3, R3, 1); ST32(R3, R_GP, VAR_SN_SPD);
    LBL("sn_spawn_food");
    CALL("fn_sn_place_food");
    a.beep(880, 55);

    LBL("sn_move_body");
    LD32(R9, R_GP, VAR_SN_LEN); SUBI(R9, R9, 1);
    LBL("sn_shift_loop");
    CMPI(R9, 0); BLE("sn_set_head");
    SUBI(R10, R9, 1);
    MULI(R10, R10, 8); ADDI(R10, R10, ARR_SN_BODY); ADD(R10, R_GP, R10);
    MULI(R11, R9, 8);  ADDI(R11, R11, ARR_SN_BODY); ADD(R11, R_GP, R11);
    LD32(R0, R10, 0); LD32(R1, R10, 4);
    ST32(R0, R11, 0); ST32(R1, R11, 4);
    SUBI(R9, R9, 1); JMP("sn_shift_loop");
    LBL("sn_set_head");
    ST32(R7, R_GP, ARR_SN_BODY + 0);
    ST32(R8, R_GP, ARR_SN_BODY + 4);
    JMP("sn_draw_all");

    LBL("sn_die");
    LDI(R0, 1); ST32(R0, R_GP, VAR_SN_OVER);
    a.beep(130, 200);
    JMP("sn_draw_all");

    LBL("sn_save_tmr");
    ST32(R0, R_GP, VAR_SN_TMR);

    LBL("sn_draw_all");
    LD32(R5, R_GP, VAR_SN_FX); MULI(R5, R5, 8); ADDI(R5, R5, 1);
    LD32(R6, R_GP, VAR_SN_FY); MULI(R6, R6, 8); ADDI(R6, R6, 15);
    LD32(R7, R_GP, VAR_TICK); ANDI(R7, R7, 16);
    LDI(R4, vcol(244, 63, 94));
    CMPI(R7, 0); BEQ("sn_fcol"); LDI(R4, vcol(250, 204, 21));
    LBL("sn_fcol");
    MOV(R0, R5); MOV(R1, R6); LDI(R2, 6); LDI(R3, 6); CALL("fn_fill_rect");

    LD32(R9, R_GP, VAR_SN_LEN);
    LDI(R8, 0);
    LBL("sn_draw_loop");
    CMP(R8, R9); BGE("sn_chk_go_ui");
    MULI(R10, R8, 8); ADDI(R10, R10, ARR_SN_BODY); ADD(R10, R_GP, R10);
    LD32(R0, R10, 0); MULI(R0, R0, 8); ADDI(R0, R0, 1);
    LD32(R1, R10, 4); MULI(R1, R1, 8); ADDI(R1, R1, 15);
    LDI(R2, 6); LDI(R3, 6);
    LDI(R4, vcol(74, 222, 128));
    CMPI(R8, 0); BNE("sn_seg_col");
    LDI(R4, vcol(187, 247, 208));
    LBL("sn_seg_col");
    CALL("fn_fill_rect");
    ADDI(R8, R8, 1); JMP("sn_draw_loop");

    LBL("sn_chk_go_ui");
    LD32(R0, R_GP, VAR_SN_OVER);
    CMPI(R0, 0); BEQ("end_frame");
    a.rect(24, 38, 112, 46, vcol(15, 23, 42));
    a.rect(26, 40, 108, 42, vcol(30, 20, 32));
    a.text(44, 46, "s_gameover", vcol(244, 63, 94), 1);
    a.text(34, 62, "s_retry_hint", vcol(226, 232, 240), 1);

    LD32(R0, R_MMIO, MMIO_KEYS_EDGE);
    ANDI(R1, R0, 0x50); CMPI(R1, 0); BEQ("sn_go_b");
    CALL("fn_sn_init"); a.beep(660, 60); JMP("end_frame");
    LBL("sn_go_b");
    ANDI(R1, R0, 0x20); CMPI(R1, 0); BEQ("end_frame");
    LDI(R0, 1); ST32(R0, R_GP, VAR_APP); JMP("end_frame");

    // ------------------------------------------------------------------------
    // SUBROUTINES: GAME HELPERS
    // ------------------------------------------------------------------------
    LBL("fn_init_stars");
    PUSH(R4); PUSH(R5); PUSH(R6);
    LDI(R4, 0);
    LBL("is_loop");
    MULI(R5, R4, 12); ADDI(R5, R5, ARR_STAR); ADD(R5, R_GP, R5);
    LD32(R6, R_MMIO, MMIO_RAND); SHRI(R6, R6, 1); LDI(R0, 160); MOD(R6, R6, R0); ST32(R6, R5, 0);
    LD32(R6, R_MMIO, MMIO_RAND); SHRI(R6, R6, 1); LDI(R0, 108); MOD(R6, R6, R0); ADDI(R6, R6, 12); ST32(R6, R5, 4);
    LD32(R6, R_MMIO, MMIO_RAND); ANDI(R6, R6, 1); ADDI(R6, R6, 1); ST32(R6, R5, 8);
    ADDI(R4, R4, 1); CMPI(R4, MAX_STAR); BLT("is_loop");
    POP(R6); POP(R5); POP(R4); RET();

    LBL("fn_update_draw_stars");
    PUSH(R4); PUSH(R5); PUSH(R6); PUSH(R7);
    LDI(R4, 0);
    LBL("uds_loop");
    MULI(R5, R4, 12); ADDI(R5, R5, ARR_STAR); ADD(R5, R_GP, R5);
    LD32(R0, R5, 0); LD32(R1, R5, 4); LD32(R6, R5, 8);
    ADD(R1, R1, R6);
    CMPI(R1, 120); BLT("uds_y_ok");
    LDI(R1, 12);
    LD32(R0, R_MMIO, MMIO_RAND); SHRI(R0, R0, 1); LDI(R7, 160); MOD(R0, R0, R7);
    ST32(R0, R5, 0);
    LBL("uds_y_ok");
    ST32(R1, R5, 4);
    LDI(R2, vcol(100, 116, 139));
    CMPI(R6, 2); BLT("uds_draw"); LDI(R2, vcol(226, 232, 240));
    LBL("uds_draw");
    CALL("fn_draw_pixel");
    ADDI(R4, R4, 1); CMPI(R4, MAX_STAR); BLT("uds_loop");
    POP(R7); POP(R6); POP(R5); POP(R4); RET();

    LBL("fn_sb_init");
    PUSH(R4);
    LDI(R0, 80); ST32(R0, R_GP, VAR_SB_PX);
    LDI(R0, 3);  ST32(R0, R_GP, VAR_SB_LIVES);
    LDI(R0, 0);  ST32(R0, R_GP, VAR_SB_SCORE);
    ST32(R0, R_GP, VAR_SB_OVER); ST32(R0, R_GP, VAR_SB_CD); ST32(R0, R_GP, VAR_SB_FLASH);
    LDI(R0, 1);  ST32(R0, R_GP, VAR_SB_WAVE); ST32(R0, R_GP, VAR_SB_EX_DIR);
    CALL("fn_sb_spawn_wave");
    POP(R4); RET();

    LBL("fn_sb_spawn_wave");
    PUSH(R4); PUSH(R5); PUSH(R6);
    LDI(R0, 12); ST32(R0, R_GP, VAR_SB_ALIVE_N);
    LDI(R0, 0);  ST32(R0, R_GP, VAR_SB_EX_TMR);
    LDI(R0, 1);  ST32(R0, R_GP, VAR_SB_EX_DIR);
    LDI(R4, 0);
    LBL("sbw_clr_pb");
    MULI(R5, R4, 12); ADDI(R5, R5, ARR_PBUL); ADD(R5, R_GP, R5);
    LDI(R6, 0); ST32(R6, R5, 0);
    ADDI(R4, R4, 1); CMPI(R4, SB_MAX_PBUL); BLT("sbw_clr_pb");

    LDI(R4, 0);
    LBL("sbw_clr_eb");
    MULI(R5, R4, 12); ADDI(R5, R5, ARR_EBUL); ADD(R5, R_GP, R5);
    LDI(R6, 0); ST32(R6, R5, 0);
    ADDI(R4, R4, 1); CMPI(R4, SB_MAX_EBUL); BLT("sbw_clr_eb");

    LDI(R4, 0);
    LBL("sbw_clr_pt");
    MULI(R5, R4, 20); ADDI(R5, R5, ARR_PART); ADD(R5, R_GP, R5);
    LDI(R6, 0); ST32(R6, R5, 0);
    ADDI(R4, R4, 1); CMPI(R4, SB_MAX_PART); BLT("sbw_clr_pt");

    LDI(R4, 0);
    LBL("sbw_en");
    MULI(R5, R4, 12); ADDI(R5, R5, ARR_ENEMY); ADD(R5, R_GP, R5);
    LDI(R6, 1); ST32(R6, R5, 0);
    LDI(R0, 4); MOD(R1, R4, R0); DIV(R2, R4, R0);
    MULI(R1, R1, 28); ADDI(R1, R1, 24); ST32(R1, R5, 4);
    MULI(R2, R2, 13); ADDI(R2, R2, 18); ST32(R2, R5, 8);
    ADDI(R4, R4, 1); CMPI(R4, SB_MAX_ENEMY); BLT("sbw_en");
    POP(R6); POP(R5); POP(R4); RET();

    LBL("fn_sb_spawn_exp");
    PUSH(R4); PUSH(R5); PUSH(R6); PUSH(R7);
    LDI(R4, 6); LDI(R5, 0);
    LBL("sbe_loop");
    MULI(R6, R5, 20); ADDI(R6, R6, ARR_PART); ADD(R6, R_GP, R6);
    LD32(R7, R6, 0); CMPI(R7, 0); BGT("sbe_next");
    LDI(R7, 16); ST32(R7, R6, 0);
    SHLI(R7, R0, 2); ST32(R7, R6, 4);
    SHLI(R7, R1, 2); ST32(R7, R6, 8);
    LD32(R7, R_MMIO, MMIO_RAND); ANDI(R7, R7, 7); SUBI(R7, R7, 3); ST32(R7, R6, 12);
    LD32(R7, R_MMIO, MMIO_RAND); ANDI(R7, R7, 7); SUBI(R7, R7, 3); ST32(R7, R6, 16);
    SUBI(R4, R4, 1); CMPI(R4, 0); BLE("sbe_done");
    LBL("sbe_next");
    ADDI(R5, R5, 1); CMPI(R5, SB_MAX_PART); BLT("sbe_loop");
    LBL("sbe_done");
    POP(R7); POP(R6); POP(R5); POP(R4); RET();

    LBL("fn_sb_update_parts");
    PUSH(R4); PUSH(R5); PUSH(R6);
    LDI(R4, 0);
    LBL("sbp_loop");
    MULI(R5, R4, 20); ADDI(R5, R5, ARR_PART); ADD(R5, R_GP, R5);
    LD32(R6, R5, 0); CMPI(R6, 0); BLE("sbp_next");
    SUBI(R6, R6, 1); ST32(R6, R5, 0);
    LD32(R0, R5, 4); LD32(R2, R5, 12); ADD(R0, R0, R2); ST32(R0, R5, 4);
    LD32(R1, R5, 8); LD32(R3, R5, 16); ADD(R1, R1, R3); ST32(R1, R5, 8);
    SARI(R0, R0, 2); SARI(R1, R1, 2);
    LDI(R2, vcol(250, 204, 21));
    CMPI(R6, 8); BGT("sbp_draw"); LDI(R2, vcol(244, 63, 94));
    LBL("sbp_draw");
    CALL("fn_draw_pixel");
    LBL("sbp_next");
    ADDI(R4, R4, 1); CMPI(R4, SB_MAX_PART); BLT("sbp_loop");
    POP(R6); POP(R5); POP(R4); RET();

    LBL("fn_sn_init");
    PUSH(R4);
    LDI(R0, 4); ST32(R0, R_GP, VAR_SN_LEN);
    LDI(R0, 0); ST32(R0, R_GP, VAR_SN_DIR); ST32(R0, R_GP, VAR_SN_NDIR);
    ST32(R0, R_GP, VAR_SN_SCORE); ST32(R0, R_GP, VAR_SN_OVER); ST32(R0, R_GP, VAR_SN_TMR);
    LDI(R0, 7); ST32(R0, R_GP, VAR_SN_SPD);
    LDI(R0, 10); LDI(R1, 6);
    ST32(R0, R_GP, ARR_SN_BODY + 0);  ST32(R1, R_GP, ARR_SN_BODY + 4);
    LDI(R0, 9);  ST32(R0, R_GP, ARR_SN_BODY + 8);  ST32(R1, R_GP, ARR_SN_BODY + 12);
    LDI(R0, 8);  ST32(R0, R_GP, ARR_SN_BODY + 16); ST32(R1, R_GP, ARR_SN_BODY + 20);
    LDI(R0, 7);  ST32(R0, R_GP, ARR_SN_BODY + 24); ST32(R1, R_GP, ARR_SN_BODY + 28);
    CALL("fn_sn_place_food");
    POP(R4); RET();

    LBL("fn_sn_place_food");
    LD32(R0, R_MMIO, MMIO_RAND); SHRI(R0, R0, 1); LDI(R1, 20); MOD(R0, R0, R1); ST32(R0, R_GP, VAR_SN_FX);
    LD32(R0, R_MMIO, MMIO_RAND); SHRI(R0, R0, 1); LDI(R1, 13); MOD(R0, R0, R1); ST32(R0, R_GP, VAR_SN_FY);
    RET();

    // ------------------------------------------------------------------------
    // SUBROUTINES: GRAPHICS & 3x5 FONT PRIMITIVES
    // ------------------------------------------------------------------------
    LBL("fn_clear_screen");
    MOV(R1, R_VRAM);
    LDI(R2, VRAM_W * VRAM_H);
    LBL("cs_loop");
    ST32(R0, R1, 0); ADDI(R1, R1, 4); SUBI(R2, R2, 1); BNE("cs_loop");
    RET();

    LBL("fn_draw_pixel");
    CMPI(R0, 0); BLT("dp_ret"); CMPI(R0, VRAM_W); BGE("dp_ret");
    CMPI(R1, 0); BLT("dp_ret"); CMPI(R1, VRAM_H); BGE("dp_ret");
    MULI(R3, R1, VRAM_W); ADD(R3, R3, R0); SHLI(R3, R3, 2); ADD(R3, R_VRAM, R3);
    ST32(R2, R3, 0);
    LBL("dp_ret");
    RET();

    LBL("fn_fill_rect");
    PUSH(R5); PUSH(R6); PUSH(R7); PUSH(R8); PUSH(R9);
    ADD(R5, R0, R2); ADD(R6, R1, R3);
    CMPI(R0, 0); BGE("fr_x1_ok"); LDI(R0, 0); LBL("fr_x1_ok");
    CMPI(R1, 0); BGE("fr_y1_ok"); LDI(R1, 0); LBL("fr_y1_ok");
    CMPI(R5, VRAM_W); BLE("fr_x2_ok"); LDI(R5, VRAM_W); LBL("fr_x2_ok");
    CMPI(R6, VRAM_H); BLE("fr_y2_ok"); LDI(R6, VRAM_H); LBL("fr_y2_ok");
    CMP(R0, R5); BGE("fr_done"); CMP(R1, R6); BGE("fr_done");
    MOV(R7, R1);
    LBL("fr_y_loop");
    MULI(R8, R7, VRAM_W); ADD(R8, R8, R0); SHLI(R8, R8, 2); ADD(R8, R_VRAM, R8);
    MOV(R9, R0);
    LBL("fr_x_loop");
    ST32(R4, R8, 0); ADDI(R8, R8, 4); ADDI(R9, R9, 1); CMP(R9, R5); BLT("fr_x_loop");
    ADDI(R7, R7, 1); CMP(R7, R6); BLT("fr_y_loop");
    LBL("fr_done");
    POP(R9); POP(R8); POP(R7); POP(R6); POP(R5); RET();

    LBL("fn_draw_char");
    PUSH(R5); PUSH(R6); PUSH(R7); PUSH(R8); PUSH(R9); PUSH(R10); PUSH(R11);
    CMPI(R2, 97); BLT("dc_case_ok"); CMPI(R2, 122); BGT("dc_case_ok"); SUBI(R2, R2, 32);
    LBL("dc_case_ok");
    CMPI(R2, 32); BLT("dc_space"); CMPI(R2, 95); BLE("dc_idx_ok");
    LBL("dc_space"); LDI(R2, 32);
    LBL("dc_idx_ok");
    SUBI(R2, R2, 32); SHLI(R2, R2, 2); LA(R5, "font_3x5"); ADD(R5, R5, R2); LD32(R5, R5, 0);
    LDI(R6, 1 << 14); MOV(R7, R0); MOV(R8, R1); MOV(R9, R3); MOV(R10, R4);
    LDI(R11, 0);
    LBL("dc_row");
    LDI(R3, 0);
    LBL("dc_col");
    AND(R0, R5, R6); CMPI(R0, 0); BEQ("dc_skip");
    MUL(R0, R3, R10); ADD(R0, R7, R0);
    MUL(R1, R11, R10); ADD(R1, R8, R1);
    CMPI(R10, 1); BNE("dc_big");
    MOV(R2, R9); PUSH(R3); CALL("fn_draw_pixel"); POP(R3); JMP("dc_skip");
    LBL("dc_big");
    MOV(R2, R10); PUSH(R3); MOV(R3, R10); MOV(R4, R9); CALL("fn_fill_rect"); POP(R3);
    LBL("dc_skip");
    SHRI(R6, R6, 1); ADDI(R3, R3, 1); CMPI(R3, 3); BLT("dc_col");
    ADDI(R11, R11, 1); CMPI(R11, 5); BLT("dc_row");
    POP(R11); POP(R10); POP(R9); POP(R8); POP(R7); POP(R6); POP(R5); RET();

    LBL("fn_draw_text");
    PUSH(R5); PUSH(R6); PUSH(R7); PUSH(R8); PUSH(R9);
    MOV(R5, R0); MOV(R6, R1); MOV(R7, R2); MOV(R8, R3); MOV(R9, R4);
    LBL("dt_loop");
    LD8(R2, R7, 0); CMPI(R2, 0); BEQ("dt_done");
    MOV(R0, R5); MOV(R1, R6); MOV(R3, R8); MOV(R4, R9); CALL("fn_draw_char");
    MULI(R0, R9, 4); ADD(R5, R5, R0); ADDI(R7, R7, 1); JMP("dt_loop");
    LBL("dt_done");
    POP(R9); POP(R8); POP(R7); POP(R6); POP(R5); RET();

    LBL("fn_draw_number");
    PUSH(R5); PUSH(R6); PUSH(R7); PUSH(R8); PUSH(R9); PUSH(R10);
    MOV(R5, R0); MOV(R6, R1); MOV(R7, R2); MOV(R8, R3); MOV(R9, R4);
    CMPI(R7, 0); BGE("dn_pos");
    LDI(R0, 0); SUB(R7, R0, R7);
    MOV(R0, R5); MOV(R1, R6); LDI(R2, '-'); MOV(R3, R8); MOV(R4, R9); CALL("fn_draw_char");
    MULI(R0, R9, 4); ADD(R5, R5, R0);
    LBL("dn_pos");
    LDI(R10, 0); LDI(R3, 10);
    LBL("dn_div");
    MOD(R0, R7, R3); PUSH(R0); ADDI(R10, R10, 1); DIV(R7, R7, R3);
    CMPI(R7, 0); BGT("dn_div");
    LBL("dn_emit");
    POP(R2); ADDI(R2, R2, '0');
    MOV(R0, R5); MOV(R1, R6); MOV(R3, R8); MOV(R4, R9); CALL("fn_draw_char");
    MULI(R0, R9, 4); ADD(R5, R5, R0); SUBI(R10, R10, 1); CMPI(R10, 0); BGT("dn_emit");
    POP(R10); POP(R9); POP(R8); POP(R7); POP(R6); POP(R5); RET();

    // ------------------------------------------------------------------------
    // STATIC ROM DATA
    // ------------------------------------------------------------------------
    LBL("s_bios_title");  a.emit_str("RAY-32 VCPU BIOS V1.0");
    LBL("s_bios_cpu");    a.emit_str("CORE: 32-BIT RISC 16-REG");
    LBL("s_bios_ram");    a.emit_str("MEM : 512KB SRAM OK");
    LBL("s_bios_vram");   a.emit_str("DISP: 160X120 RGBA32");
    LBL("s_bios_boot");   a.emit_str("BOOTING RAY-OS...");
    LBL("s_rayos");       a.emit_str("RAY-OS");
    LBL("s_select_app");  a.emit_str("SELECT APP OR CLICK ICON");
    LBL("s_app_plasma");  a.emit_str("PLASMA");
    LBL("s_app_blitz");   a.emit_str("BLITZ");
    LBL("s_app_snake");   a.emit_str("SNAKE");
    LBL("s_desc_plasma"); a.emit_str("60FPS VCPU PLASMA SHADER");
    LBL("s_desc_blitz");  a.emit_str("ARCADE SPACE SHOOTER");
    LBL("s_desc_snake");  a.emit_str("NEON GRID SNAKE GAME");
    LBL("s_plasma_logo"); a.emit_str("RAY-32");
    LBL("s_plasma_hud");  a.emit_str("PLASMA FX   [B/HOME]:EXIT");
    LBL("s_score");       a.emit_str("SCR:");
    LBL("s_wave");        a.emit_str("WV:");
    LBL("s_best");        a.emit_str("BST:");
    LBL("s_gameover");    a.emit_str("GAME OVER!");
    LBL("s_retry_hint");  a.emit_str("A:RETRY   B:HOME");

    LBL("sin_table");
    for (int i = 0; i < 256; i++) {
        auto s = static_cast<int32_t>(std::round(std::sin(static_cast<double>(i) * 2.0 * 3.14159265358979 / 256.0) * 127.0));
        a.emit32(static_cast<uint32_t>(s));
    }

    LBL("plasma_palette");
    for (int i = 0; i < 64; i++) {
        double t = static_cast<double>(i) * 2.0 * 3.14159265358979 / 64.0;
        auto r = static_cast<uint8_t>(127.5 + 127.5 * std::sin(t));
        auto g = static_cast<uint8_t>(127.5 + 127.5 * std::sin(t + 2.09439));
        auto b = static_cast<uint8_t>(127.5 + 127.5 * std::sin(t + 4.18879));
        a.emit32(vcol(r, g, b));
    }

    std::array<uint32_t, 64> font{};
    font['!' - 32] = pack3x5(".#.", ".#.", ".#.", "...", ".#.");
    font['-' - 32] = pack3x5("...", "...", "###", "...", "...");
    font['.' - 32] = pack3x5("...", "...", "...", "...", ".#.");
    font['/' - 32] = pack3x5("..#", "..#", ".#.", "#..", "#..");
    font[':' - 32] = pack3x5("...", ".#.", "...", ".#.", "...");
    font['[' - 32] = pack3x5("###", "#..", "#..", "#..", "###");
    font[']' - 32] = pack3x5("###", "..#", "..#", "..#", "###");
    font['0' - 32] = pack3x5("###", "#.#", "#.#", "#.#", "###");
    font['1' - 32] = pack3x5(".#.", "##.", ".#.", ".#.", "###");
    font['2' - 32] = pack3x5("###", "..#", "###", "#..", "###");
    font['3' - 32] = pack3x5("###", "..#", "###", "..#", "###");
    font['4' - 32] = pack3x5("#.#", "#.#", "###", "..#", "..#");
    font['5' - 32] = pack3x5("###", "#..", "###", "..#", "###");
    font['6' - 32] = pack3x5("###", "#..", "###", "#.#", "###");
    font['7' - 32] = pack3x5("###", "..#", "..#", ".#.", ".#.");
    font['8' - 32] = pack3x5("###", "#.#", "###", "#.#", "###");
    font['9' - 32] = pack3x5("###", "#.#", "###", "..#", "###");
    font['A' - 32] = pack3x5(".#.", "#.#", "###", "#.#", "#.#");
    font['B' - 32] = pack3x5("##.", "#.#", "##.", "#.#", "##.");
    font['C' - 32] = pack3x5("###", "#..", "#..", "#..", "###");
    font['D' - 32] = pack3x5("##.", "#.#", "#.#", "#.#", "##.");
    font['E' - 32] = pack3x5("###", "#..", "##.", "#..", "###");
    font['F' - 32] = pack3x5("###", "#..", "##.", "#..", "#..");
    font['G' - 32] = pack3x5("###", "#..", "#.#", "#.#", "###");
    font['H' - 32] = pack3x5("#.#", "#.#", "###", "#.#", "#.#");
    font['I' - 32] = pack3x5("###", ".#.", ".#.", ".#.", "###");
    font['J' - 32] = pack3x5("..#", "..#", "..#", "#.#", "###");
    font['K' - 32] = pack3x5("#.#", "#.#", "##.", "#.#", "#.#");
    font['L' - 32] = pack3x5("#..", "#..", "#..", "#..", "###");
    font['M' - 32] = pack3x5("#.#", "###", "###", "#.#", "#.#");
    font['N' - 32] = pack3x5("###", "#.#", "#.#", "#.#", "#.#");
    font['O' - 32] = pack3x5("###", "#.#", "#.#", "#.#", "###");
    font['P' - 32] = pack3x5("###", "#.#", "###", "#..", "#..");
    font['Q' - 32] = pack3x5("###", "#.#", "#.#", "###", "..#");
    font['R' - 32] = pack3x5("###", "#.#", "##.", "#.#", "#.#");
    font['S' - 32] = pack3x5("###", "#..", "###", "..#", "###");
    font['T' - 32] = pack3x5("###", ".#.", ".#.", ".#.", ".#.");
    font['U' - 32] = pack3x5("#.#", "#.#", "#.#", "#.#", "###");
    font['V' - 32] = pack3x5("#.#", "#.#", "#.#", "#.#", ".#.");
    font['W' - 32] = pack3x5("#.#", "#.#", "###", "###", "#.#");
    font['X' - 32] = pack3x5("#.#", "#.#", ".#.", "#.#", "#.#");
    font['Y' - 32] = pack3x5("#.#", "#.#", ".#.", ".#.", ".#.");
    font['Z' - 32] = pack3x5("###", "..#", ".#.", "#..", "###");

    LBL("font_3x5");
    for (uint32_t w : font) a.emit32(w);

    a.resolve();
    return a.pc();
}

// ============================================================================
//  GUI HELPERS
// ============================================================================
static void DrawBorderedRoundedRect(Rectangle r, float roundness, Color fill, Color border, float thick) {
    DrawRectangleRounded(r, roundness, 10, border);
    Rectangle inner{ r.x + thick, r.y + thick, r.width - thick * 2.0f, r.height - thick * 2.0f };
    DrawRectangleRounded(inner, roundness, 10, fill);
}

static bool DrawUiButton(Rectangle r, const char* label, Color bg, Color hover, Color textCol, bool active) {
    Vector2 m = GetMousePosition();
    bool over = CheckCollisionPointRec(m, r);
    bool clicked = over && IsMouseButtonPressed(MOUSE_BUTTON_LEFT);
    Color fill = active ? Color{ 34, 211, 238, 45 } : (over ? hover : bg);
    Color brd = active ? Color{ 56, 189, 248, 255 } : Color{ 51, 65, 85, 255 };
    DrawBorderedRoundedRect(r, 0.25f, fill, brd, 1.5f);
    int tw = MeasureText(label, 12);
    DrawText(label, static_cast<int>(r.x + (r.width - tw) * 0.5f), static_cast<int>(r.y + (r.height - 12) * 0.5f), 12, textCol);
    return clicked;
}

// ============================================================================
//  MAIN APPLICATION
// ============================================================================
int main() {
    constexpr int WIN_W = 1200;
    constexpr int WIN_H = 720;

    InitWindow(WIN_W, WIN_H, "RAY-32 // 32-Bit Virtual CPU & Pocket Cyber-Computer (C++)");
    SetTargetFPS(60);
    SetExitKey(KEY_NULL);

    bool audio_ok = false;
    AudioStream astream{};
    InitAudioDevice();
    if (IsAudioDeviceReady()) {
        SetAudioStreamBufferSizeDefault(1024);
        astream = LoadAudioStream(22050, 16, 1);
        SetAudioStreamCallback(astream, AudioStreamCb);
        PlayAudioStream(astream);
        audio_ok = true;
    }

    CPU32 cpu;
    uint32_t rom_bytes = build_firmware_rom(cpu.mem);
    cpu.reset();

    Image blank = GenImageColor(VRAM_W, VRAM_H, BLACK);
    Texture2D screen_tex = LoadTextureFromImage(blank);
    UnloadImage(blank);
    SetTextureFilter(screen_tex, TEXTURE_FILTER_POINT);
    std::array<Color, VRAM_W* VRAM_H> vram_pixels{};

    bool paused = false;
    bool step_once = false;
    bool show_dev = true;
    bool crt_fx = true;
    int  speed_mult = 1;
    int  mem_tab = 0; // 0=STACK, 1=RAM, 2=VRAM, 3=MMIO
    uint32_t prev_keys = 0;
    bool prev_mouse_down = false;
    double boot_time = GetTime();

    while (!WindowShouldClose()) {
        // 1. Device & Screen Layout
        float dev_w = 708.0f;
        float dev_h = 664.0f;
        float dev_x = show_dev ? 22.0f : (WIN_W - dev_w) * 0.5f;
        float dev_y = (WIN_H - dev_h) * 0.5f;

        Rectangle chassis{ dev_x, dev_y, dev_w, dev_h };
        Rectangle screen_rec{ dev_x + 34.0f, dev_y + 54.0f, 640.0f, 480.0f };

        Rectangle dpad_u{ dev_x + 76,  dev_y + 554, 34, 28 };
        Rectangle dpad_d{ dev_x + 76,  dev_y + 614, 34, 28 };
        Rectangle dpad_l{ dev_x + 42,  dev_y + 584, 34, 28 };
        Rectangle dpad_r{ dev_x + 110, dev_y + 584, 34, 28 };
        Rectangle btn_home{ dev_x + 210, dev_y + 580, 68, 30 };
        Rectangle btn_crt{ dev_x + 288, dev_y + 580, 64, 30 };
        Rectangle btn_mute{ dev_x + 362, dev_y + 580, 64, 30 };
        Rectangle btn_dev{ dev_x + 436, dev_y + 580, 68, 30 };
        Vector2   btn_b_c{ dev_x + 566, dev_y + 612 };
        Vector2   btn_a_c{ dev_x + 634, dev_y + 584 };

        Vector2 mp = GetMousePosition();
        bool mdown = IsMouseButtonDown(MOUSE_BUTTON_LEFT);

        // 2. Host Input -> MMIO
        uint32_t keys = 0;
        if (IsKeyDown(KEY_UP) || IsKeyDown(KEY_W) || (mdown && CheckCollisionPointRec(mp, dpad_u))) keys |= 0x01;
        if (IsKeyDown(KEY_DOWN) || IsKeyDown(KEY_S) || (mdown && CheckCollisionPointRec(mp, dpad_d))) keys |= 0x02;
        if (IsKeyDown(KEY_LEFT) || IsKeyDown(KEY_A) || (mdown && CheckCollisionPointRec(mp, dpad_l))) keys |= 0x04;
        if (IsKeyDown(KEY_RIGHT) || IsKeyDown(KEY_D) || (mdown && CheckCollisionPointRec(mp, dpad_r))) keys |= 0x08;
        if (IsKeyDown(KEY_SPACE) || IsKeyDown(KEY_Z) || (mdown && CheckCollisionPointCircle(mp, btn_a_c, 24))) keys |= 0x10;
        if (IsKeyDown(KEY_X) || IsKeyDown(KEY_LEFT_SHIFT) || (mdown && CheckCollisionPointCircle(mp, btn_b_c, 24))) keys |= 0x20;
        if (IsKeyDown(KEY_ENTER))  keys |= 0x40;
        if (IsKeyDown(KEY_ESCAPE)) keys |= 0x80;

        cpu.mmio_keys_edge = keys & ~prev_keys;
        cpu.mmio_keys = keys;
        prev_keys = keys;

        if (CheckCollisionPointRec(mp, screen_rec)) {
            cpu.mmio_mouse_x = static_cast<int32_t>((mp.x - screen_rec.x) * VRAM_W / screen_rec.width);
            cpu.mmio_mouse_y = static_cast<int32_t>((mp.y - screen_rec.y) * VRAM_H / screen_rec.height);
            cpu.mmio_mouse_btn = (mdown ? 1u : 0u) | ((mdown && !prev_mouse_down) ? 2u : 0u);
        }
        else {
            cpu.mmio_mouse_x = -1;
            cpu.mmio_mouse_y = -1;
            cpu.mmio_mouse_btn = 0;
        }
        prev_mouse_down = mdown;

        cpu.mmio_time_ms = static_cast<uint32_t>((GetTime() - boot_time) * 1000.0);
        cpu.mmio_frame++;

        // 3. Execute Virtual CPU
        cpu.prev_r = cpu.r;
        if (!paused) {
            cpu.vsync_wait = false;
            uint32_t max_steps = static_cast<uint32_t>(450000 * speed_mult);
            uint32_t steps = 0;
            while (!cpu.halted && !cpu.vsync_wait && steps < max_steps) {
                cpu.step();
                steps++;
            }
            cpu.last_frame_cycles = steps;
        }
        else if (step_once) {
            cpu.vsync_wait = false;
            cpu.step();
            cpu.last_frame_cycles = 1;
            step_once = false;
        }

        // Upload VCPU VRAM -> Texture
        for (int i = 0; i < VRAM_W * VRAM_H; i++) {
            uint32_t base = VRAM_BASE + static_cast<uint32_t>(i) * 4u;
            vram_pixels[i].r = cpu.mem[base + 0];
            vram_pixels[i].g = cpu.mem[base + 1];
            vram_pixels[i].b = cpu.mem[base + 2];
            vram_pixels[i].a = cpu.mem[base + 3];
        }
        UpdateTexture(screen_tex, vram_pixels.data());

        // 4. Render GUI
        BeginDrawing();
        ClearBackground(Color{ 9, 12, 18, 255 });

        for (int gx = 0; gx < WIN_W; gx += 40) DrawLine(gx, 0, gx, WIN_H, Color{ 18, 24, 36, 120 });
        for (int gy = 0; gy < WIN_H; gy += 40) DrawLine(0, gy, WIN_W, gy, Color{ 18, 24, 36, 120 });

        // Device Chassis
        DrawRectangleRounded(Rectangle{ chassis.x + 8, chassis.y + 12, chassis.width, chassis.height },
            0.05f, 12, Color{ 0, 0, 0, 140 });
        DrawBorderedRoundedRect(chassis, 0.05f, Color{ 22, 28, 39, 255 }, Color{ 56, 70, 96, 255 }, 2.0f);

        // Top Bezel
        DrawCircle(static_cast<int>(dev_x + 42), static_cast<int>(dev_y + 27), 5, Color{ 10, 14, 20, 255 });
        DrawCircle(static_cast<int>(dev_x + 42), static_cast<int>(dev_y + 27), 2, Color{ 56, 189, 248, 160 });
        DrawText("RAY-32  //  32-BIT VIRTUAL COMPUTER", static_cast<int>(dev_x + 60), static_cast<int>(dev_y + 20), 14, Color{ 148, 163, 184, 255 });

        for (int s = 0; s < 5; s++) {
            DrawRectangleRounded(Rectangle{ dev_x + 430 + s * 10, dev_y + 22, 4, 10 }, 0.5f, 4, Color{ 10, 14, 20, 255 });
        }

        // LEDs: PWR, CPU, SND
        DrawCircle(static_cast<int>(dev_x + 530), static_cast<int>(dev_y + 27), 4, Color{ 34, 197, 94, 255 });
        DrawText("PWR", static_cast<int>(dev_x + 538), static_cast<int>(dev_y + 22), 10, Color{ 100, 116, 139, 255 });

        Color cpu_led = (!paused && cpu.last_frame_cycles > 0) ? Color{ 56, 189, 248, 255 } : Color{ 30, 41, 59, 255 };
        DrawCircle(static_cast<int>(dev_x + 580), static_cast<int>(dev_y + 27), 4, cpu_led);
        DrawText("CPU", static_cast<int>(dev_x + 588), static_cast<int>(dev_y + 22), 10, Color{ 100, 116, 139, 255 });

        bool snd_on = (g_beep_samples.load(std::memory_order_relaxed) > 0 && !g_muted.load(std::memory_order_relaxed));
        DrawCircle(static_cast<int>(dev_x + 630), static_cast<int>(dev_y + 27), 4, snd_on ? Color{ 244, 63, 94, 255 } : Color{ 30, 41, 59, 255 });
        DrawText("SND", static_cast<int>(dev_x + 638), static_cast<int>(dev_y + 22), 10, Color{ 100, 116, 139, 255 });

        // Screen Bezel + Texture
        DrawBorderedRoundedRect(
            Rectangle{ screen_rec.x - 8, screen_rec.y - 8, screen_rec.width + 16, screen_rec.height + 16 },
            0.02f, Color{ 6, 8, 12, 255 }, Color{ 40, 52, 74, 255 }, 2.0f
        );
        DrawTexturePro(screen_tex, Rectangle{ 0, 0, VRAM_W, VRAM_H }, screen_rec, Vector2{ 0, 0 }, 0.0f, WHITE);

        if (crt_fx) {
            for (int sy = static_cast<int>(screen_rec.y); sy < static_cast<int>(screen_rec.y + screen_rec.height); sy += 4) {
                DrawRectangle(static_cast<int>(screen_rec.x), sy, static_cast<int>(screen_rec.width), 1, Color{ 0, 0, 0, 55 });
            }
            DrawRectangleGradientV(
                static_cast<int>(screen_rec.x), static_cast<int>(screen_rec.y), static_cast<int>(screen_rec.width), 90,
                Color{ 255, 255, 255, 14 }, Color{ 255, 255, 255, 0 }
            );
        }

        // Tactile D-Pad
        DrawRectangleRounded(Rectangle{ dpad_l.x - 4, dpad_l.y - 4, 110, 36 }, 0.25f, 6, Color{ 12, 16, 24, 255 });
        DrawRectangleRounded(Rectangle{ dpad_u.x - 4, dpad_u.y - 4, 42, 96 }, 0.25f, 6, Color{ 12, 16, 24, 255 });
        DrawRectangleRounded(dpad_u, 0.2f, 4, (keys & 0x01) ? Color{ 56, 189, 248, 255 } : Color{ 36, 45, 62, 255 });
        DrawRectangleRounded(dpad_d, 0.2f, 4, (keys & 0x02) ? Color{ 56, 189, 248, 255 } : Color{ 36, 45, 62, 255 });
        DrawRectangleRounded(dpad_l, 0.2f, 4, (keys & 0x04) ? Color{ 56, 189, 248, 255 } : Color{ 36, 45, 62, 255 });
        DrawRectangleRounded(dpad_r, 0.2f, 4, (keys & 0x08) ? Color{ 56, 189, 248, 255 } : Color{ 36, 45, 62, 255 });
        DrawText("^", static_cast<int>(dpad_u.x) + 13, static_cast<int>(dpad_u.y) + 7, 14, WHITE);
        DrawText("v", static_cast<int>(dpad_d.x) + 13, static_cast<int>(dpad_d.y) + 7, 14, WHITE);
        DrawText("<", static_cast<int>(dpad_l.x) + 13, static_cast<int>(dpad_l.y) + 7, 14, WHITE);
        DrawText(">", static_cast<int>(dpad_r.x) + 13, static_cast<int>(dpad_r.y) + 7, 14, WHITE);

        // Bezel Pill Buttons
        if (DrawUiButton(btn_home, "HOME", Color{ 30, 41, 59, 255 }, Color{ 45, 58, 82, 255 }, WHITE, false)) {
            cpu.mmio_home_req = 1;
        }
        if (DrawUiButton(btn_crt, "CRT", Color{ 30, 41, 59, 255 }, Color{ 45, 58, 82, 255 }, WHITE, crt_fx)) {
            crt_fx = !crt_fx;
        }
        bool muted_now = g_muted.load(std::memory_order_relaxed);
        if (DrawUiButton(btn_mute, muted_now ? "MUTED" : "SOUND", Color{ 30, 41, 59, 255 }, Color{ 45, 58, 82, 255 }, WHITE, !muted_now)) {
            g_muted.store(!muted_now, std::memory_order_relaxed);
        }
        if (DrawUiButton(btn_dev, "CPU DEV", Color{ 30, 41, 59, 255 }, Color{ 45, 58, 82, 255 }, WHITE, show_dev)) {
            show_dev = !show_dev;
        }
        DrawText("ARROWS/WASD: MOVE   SPACE/Z: A   X: B   ESC/HOME: OS",
            static_cast<int>(dev_x + 178), static_cast<int>(dev_y + 626), 11, Color{ 100, 116, 139, 255 });

        // Tactile A & B Arcade Buttons
        DrawCircle(static_cast<int>(btn_b_c.x), static_cast<int>(btn_b_c.y), 26, Color{ 12, 16, 24, 255 });
        DrawCircle(static_cast<int>(btn_b_c.x), static_cast<int>(btn_b_c.y), 22, (keys & 0x20) ? Color{ 244, 63, 94, 255 } : Color{ 159, 18, 57, 255 });
        DrawText("B", static_cast<int>(btn_b_c.x) - 5, static_cast<int>(btn_b_c.y) - 8, 18, WHITE);

        DrawCircle(static_cast<int>(btn_a_c.x), static_cast<int>(btn_a_c.y), 26, Color{ 12, 16, 24, 255 });
        DrawCircle(static_cast<int>(btn_a_c.x), static_cast<int>(btn_a_c.y), 22, (keys & 0x10) ? Color{ 56, 189, 248, 255 } : Color{ 14, 116, 144, 255 });
        DrawText("A", static_cast<int>(btn_a_c.x) - 5, static_cast<int>(btn_a_c.y) - 8, 18, WHITE);

        // 5. Hardware Telemetry & Debugger Sidebar
        if (show_dev) {
            Rectangle panel{ 750, 28, 428, 664 };
            DrawBorderedRoundedRect(panel, 0.03f, Color{ 15, 20, 30, 255 }, Color{ 38, 50, 72, 255 }, 1.5f);

            DrawText("VCPU-32 TELEMETRY", 768, 42, 16, Color{ 56, 189, 248, 255 });
            DrawText(TextFormat("ROM: %u B | FPS: %d", rom_bytes, GetFPS()), 988, 45, 12, Color{ 148, 163, 184, 255 });

            if (DrawUiButton(Rectangle{ 768, 70, 82, 26 }, paused ? "RESUME" : "PAUSE",
                Color{ 24, 34, 52, 255 }, Color{ 36, 50, 74, 255 }, WHITE, paused)) {
                paused = !paused;
            }
            if (DrawUiButton(Rectangle{ 858, 70, 68, 26 }, "STEP",
                Color{ 24, 34, 52, 255 }, Color{ 36, 50, 74, 255 }, WHITE, false)) {
                paused = true;
                step_once = true;
            }
            if (DrawUiButton(Rectangle{ 934, 70, 72, 26 }, "RESET",
                Color{ 24, 34, 52, 255 }, Color{ 60, 30, 42, 255 }, WHITE, false)) {
                cpu.reset();
                paused = false;
            }
            if (DrawUiButton(Rectangle{ 1014, 70, 76, 26 }, speed_mult == 1 ? "CLK 1X" : "CLK 2X",
                Color{ 24, 34, 52, 255 }, Color{ 36, 50, 74, 255 }, WHITE, speed_mult == 2)) {
                speed_mult = (speed_mult == 1) ? 2 : 1;
            }
            const char* state_str = paused ? "PAUSED" : (cpu.halted ? "HALTED" : (cpu.vsync_wait ? "VSYNC" : "BUSY"));
            Color state_col = paused ? Color{ 250, 204, 21, 255 } : Color{ 74, 222, 128, 255 };
            DrawText(state_str, 1104, 76, 13, state_col);

            float mhz = (cpu.last_frame_cycles * 60.0f) / 1000000.0f;
            DrawText(TextFormat("INSTR/FRAME: %-7u  EFF. CLOCK: %.2f MHz", cpu.last_frame_cycles, mhz),
                768, 106, 12, Color{ 148, 163, 184, 255 });

            // 16 Registers + Flags
            DrawLine(768, 126, 1160, 126, Color{ 30, 41, 59, 255 });
            DrawText("32-BIT REGISTERS", 768, 134, 12, Color{ 100, 116, 139, 255 });
            DrawText(TextFormat("FLAGS [Z:%d N:%d C:%d V:%d]",
                (cpu.flags & FLAG_Z) ? 1 : 0, (cpu.flags & FLAG_N) ? 1 : 0,
                (cpu.flags & FLAG_C) ? 1 : 0, (cpu.flags & FLAG_V) ? 1 : 0),
                980, 134, 12, Color{ 250, 204, 21, 255 });

            for (int i = 0; i < 16; i++) {
                int col = i % 2;
                int row = i / 2;
                int rx = 768 + col * 196;
                int ry = 154 + row * 18;
                bool changed = (cpu.r[i] != cpu.prev_r[i]);
                Color val_col = changed ? Color{ 56, 189, 248, 255 } : Color{ 226, 232, 240, 255 };
                DrawText(TextFormat("%-4s: %08X", reg_name(static_cast<uint32_t>(i)), cpu.r[i]), rx, ry, 12, val_col);
            }
            DrawText(TextFormat("PC  : %08X   CYCLES: %llu", cpu.pc, static_cast<unsigned long long>(cpu.total_cycles)),
                768, 302, 12, Color{ 167, 139, 250, 255 });

            // Live Disassembler
            DrawLine(768, 324, 1160, 324, Color{ 30, 41, 59, 255 });
            DrawText("LIVE DISASSEMBLER (AROUND PC)", 768, 332, 12, Color{ 100, 116, 139, 255 });
            DrawRectangleRounded(Rectangle{ 766, 350, 396, 166 }, 0.04f, 6, Color{ 10, 14, 20, 255 });

            int32_t base_pc = static_cast<int32_t>(cpu.pc) - 12;
            if (base_pc < 0) base_pc = 0;
            for (int line = 0; line < 9; line++) {
                uint32_t addr = static_cast<uint32_t>(base_pc + line * 4);
                uint32_t iw = cpu.read32(addr);
                std::string dstr = disasm_instr(addr, iw);
                bool is_pc = (addr == cpu.pc);
                int ly = 356 + line * 17;
                if (is_pc) DrawRectangle(770, ly - 1, 388, 16, Color{ 56, 189, 248, 35 });
                DrawText(TextFormat("%c%05X: %08X  %s", is_pc ? '>' : ' ', addr, iw, dstr.c_str()),
                    774, ly, 12, is_pc ? Color{ 250, 204, 21, 255 } : Color{ 148, 163, 184, 255 });
            }

            // Live Memory Inspector
            DrawLine(768, 524, 1160, 524, Color{ 30, 41, 59, 255 });
            DrawText("MEMORY", 768, 534, 12, Color{ 100, 116, 139, 255 });
            const char* tabs[4] = { "STACK", "RAM", "VRAM", "MMIO" };
            for (int t = 0; t < 4; t++) {
                if (DrawUiButton(Rectangle{ 830.0f + t * 82.0f, 530.0f, 74.0f, 22.0f }, tabs[t],
                    Color{ 24, 34, 52, 255 }, Color{ 36, 50, 74, 255 }, WHITE, mem_tab == t)) {
                    mem_tab = t;
                }
            }

            DrawRectangleRounded(Rectangle{ 766, 558, 396, 122 }, 0.04f, 6, Color{ 10, 14, 20, 255 });
            uint32_t view_base = STACK_TOP - 64;
            if (mem_tab == 1) view_base = RAM_BASE;
            else if (mem_tab == 2) view_base = VRAM_BASE;
            else if (mem_tab == 3) view_base = MMIO_BASE;

            for (int row = 0; row < 6; row++) {
                uint32_t a_row = view_base + static_cast<uint32_t>(row) * 16u;
                uint32_t w0 = cpu.read32(a_row + 0);
                uint32_t w1 = cpu.read32(a_row + 4);
                uint32_t w2 = cpu.read32(a_row + 8);
                uint32_t w3 = cpu.read32(a_row + 12);
                DrawText(TextFormat("%05X: %08X %08X %08X %08X", a_row, w0, w1, w2, w3),
                    774, 566 + row * 18, 11, Color{ 148, 163, 184, 255 });
            }
        }

        EndDrawing();
    }

    if (audio_ok) {
        UnloadAudioStream(astream);
        CloseAudioDevice();
    }
    UnloadTexture(screen_tex);
    CloseWindow();
    return 0;
}