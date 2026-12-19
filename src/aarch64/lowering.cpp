// The AArch64 backend after instruction selection: the register file as the shared
// allocators see it, branch layout, frame lowering, object emission, the whole pipeline, and
// the Linux startup runtime.

#include "alpine/aarch64/aarch64.hpp"
#include "alpine/aarch64/codegen.hpp"
#include "alpine/aarch64/encoder.hpp"
#include "alpine/codegen/codegen.hpp"

#include <algorithm>
#include <array>
#include <numeric>
#include <optional>

namespace alpine::aarch64 {

namespace {

using mir::operand;
using mir::operand_kind;
using mir::reg;

std::unexpected<std::string> fail(std::string message) {
    return std::unexpected(std::move(message));
}

i64 align_to(i64 value, i64 align) {
    return (value + align - 1) / align * align;
}

constexpr std::array<reg, 25> allocatable_gpr = {
    x(0),  x(1),  x(2),  x(3),  x(4),  x(5),  x(6),  x(7),  x(8),  x(9),  x(10), x(11), x(12),
    x(13), x(14), x(19), x(20), x(21), x(22), x(23), x(24), x(25), x(26), x(27), x(28)};

constexpr std::array<reg, 30> allocatable_fpr = {
    v(0),  v(1),  v(2),  v(3),  v(4),  v(5),  v(6),  v(7),  v(16), v(17),
    v(18), v(19), v(20), v(21), v(22), v(23), v(24), v(25), v(26), v(27),
    v(28), v(29), v(8),  v(9),  v(10), v(11), v(12), v(13), v(14), v(15)};

// Vectors only get the caller-saved v registers: v8 to v15 keep only their low halves across
// calls.
constexpr std::array<reg, 22> allocatable_vec = {
    v(0),  v(1),  v(2),  v(3),  v(4),  v(5),  v(6),  v(7),  v(16), v(17), v(18),
    v(19), v(20), v(21), v(22), v(23), v(24), v(25), v(26), v(27), v(28), v(29)};

constexpr std::array<reg, 2> scratch_gpr = {ip0, ip1};
constexpr std::array<reg, 2> scratch_fpr = {v(30), v(31)};
// The other order, so that an instruction that reads one float and one vector from stack
// slots gets two different registers.
constexpr std::array<reg, 2> scratch_vec = {v(31), v(30)};

class aarch64_registers final : public mir::register_target {
public:
    [[nodiscard]] std::span<const reg> allocatable(u8 reg_class) const override {
        return reg_class == fpr_class   ? std::span<const reg>(allocatable_fpr)
               : reg_class == vec_class ? std::span<const reg>(allocatable_vec)
                                        : std::span<const reg>(allocatable_gpr);
    }
    [[nodiscard]] std::span<const reg> scratch(u8 reg_class) const override {
        return reg_class == fpr_class   ? std::span<const reg>(scratch_fpr)
               : reg_class == vec_class ? std::span<const reg>(scratch_vec)
                                        : std::span<const reg>(scratch_gpr);
    }
    [[nodiscard]] bool callee_saved(reg r) const override {
        return (r >= x(19) && r <= x(28)) || (r >= v(8) && r <= v(15));
    }
    [[nodiscard]] bool reserved(reg r) const override {
        return r == sp || r == zr || r == fp || r == lr || r == x(18);
    }
    [[nodiscard]] bool ends_block(const mir::instr& i) const override {
        auto o = static_cast<op>(i.op);
        return o == op::b || o == op::ret || o == op::brk;
    }
    [[nodiscard]] bool is_copy(const mir::function& f, const mir::instr& i) const override {
        if (static_cast<op>(i.op) != op::mov || i.ops.size() != 2 ||
            i.ops[0].kind != operand_kind::reg_ref || i.ops[1].kind != operand_kind::reg_ref) {
            return false;
        }
        reg a = i.ops[0].r;
        reg b = i.ops[1].r;
        if (mir::is_virtual(a) && mir::is_virtual(b) && f.vreg_class(a) != f.vreg_class(b)) {
            return false; // a float to or from a vector: the two cannot share a register
        }
        return holds_fpr(f, a) == holds_fpr(f, b);
    }
    [[nodiscard]] bool removable_copy(const mir::instr& i) const override {
        return i.ops[0].size == i.ops[1].size;
    }
    [[nodiscard]] mir::instr load(reg r, const operand& slot, u8 size, u8) const override {
        return make(op::ldr, {operand::def_reg(r, size), slot});
    }
    [[nodiscard]] mir::instr store(reg r, const operand& slot, u8 size, u8) const override {
        return make(op::str, {operand::use_reg(r, size), slot});
    }
    [[nodiscard]] bool defs_share_scratch() const override { return true; }
};

bool is_branch_to_block(const mir::instr& i) {
    auto o = static_cast<op>(i.op);
    return (o == op::b || o == op::bcc || o == op::cbz || o == op::cbnz) && !i.ops.empty() &&
           i.ops.back().kind == operand_kind::block;
}

/// Lets blocks fall through to the next one: a b to the next block goes, and "b.cond next;
/// b other" becomes "b.!cond other" (cbz and cbnz swap likewise).
void layout_branches(mir::function& f) {
    auto& blocks = f.blocks();
    auto is_jump = [](const mir::instr& i) {
        return static_cast<op>(i.op) == op::b && i.ops.size() == 1 &&
               i.ops[0].kind == operand_kind::block;
    };
    // Branches to a block that only jumps on (or is empty and falls through) go straight to
    // where it leads.
    auto forward = [&](usize b) -> std::optional<usize> {
        const auto& code = blocks[b].instrs;
        if (code.empty()) {
            return b + 1 < blocks.size() ? std::optional<usize>(b + 1) : std::nullopt;
        }
        if (code.size() == 1 && is_jump(code[0])) {
            return static_cast<usize>(code[0].ops[0].imm);
        }
        return std::nullopt;
    };
    auto destination = [&](usize b) {
        for (usize hops = 0; hops < blocks.size(); ++hops) {
            std::optional<usize> next = forward(b);
            if (!next || *next == b) {
                break;
            }
            b = *next;
        }
        return b;
    };
    for (mir::block& block : blocks) {
        for (mir::instr& i : block.instrs) {
            if (is_branch_to_block(i)) {
                i.ops.back().imm =
                    static_cast<i64>(destination(static_cast<usize>(i.ops.back().imm)));
            }
        }
    }
    for (usize b = 0; b + 1 < blocks.size(); ++b) {
        auto& code = blocks[b].instrs;
        auto next = static_cast<i64>(b + 1);
        if (!code.empty() && is_jump(code.back()) && code.back().ops[0].imm == next) {
            code.pop_back();
        } else if (code.size() >= 2 && is_jump(code.back()) &&
                   is_branch_to_block(code[code.size() - 2]) &&
                   code[code.size() - 2].ops.back().imm == next) {
            mir::instr& conditional = code[code.size() - 2];
            auto o = static_cast<op>(conditional.op);
            if (o == op::bcc) {
                conditional.cond = static_cast<u8>(invert(static_cast<cond>(conditional.cond)));
            } else if (o == op::cbz || o == op::cbnz) {
                conditional.op = static_cast<u16>(o == op::cbz ? op::cbnz : op::cbz);
            } else {
                continue;
            }
            conditional.ops.back().imm = code.back().ops[0].imm;
            code.pop_back();
        }
    }
}

/// Instructions that set dst to base + offset, for any offset.
void add_address(std::vector<mir::instr>& out, reg dst, reg base, i64 offset) {
    if (offset > -(i64{1} << 24) && offset < (i64{1} << 24)) {
        mir::memory m;
        m.base = base;
        m.disp = static_cast<i32>(offset);
        out.push_back(make(op::addr, {operand::def_reg(dst, 8), operand::mem_ref(m, 8)}));
        return;
    }
    out.push_back(
        make(op::mov, {operand::def_reg(frame_scratch, 8), operand::immediate(offset, 8)}));
    out.push_back(make(op::add, {operand::def_reg(dst, 8), operand::use_reg(base, 8),
                                 operand::use_reg(frame_scratch, 8)}));
}

} // namespace

const mir::register_target& registers() {
    static const aarch64_registers target;
    return target;
}

std::expected<usize, std::string> scalarize_vectors(lil::module& m) {
    lil::type_table& types = m.types();
    const lil::data_layout& layout = m.layout();
    // As GCC passes vector_size types under AAPCS64: 8 bytes in a d register, 16 in a q
    // register, and bigger ones as composites of more than 16 bytes, by reference to a copy.
    // i1 lanes have no C type.
    auto c_type = [&types, &layout](const lil::type* t) -> const lil::type* {
        u64 size = layout.store_size(t);
        if (t->element()->is_bool() || size % 8 != 0 || size == 0) {
            return nullptr;
        }
        if (size == 8) {
            return types.floating(float_format::f64);
        }
        if (size == 16) {
            return types.vector(types.i64(), 2);
        }
        return types.array(types.i64(), size / 8);
    };
    codegen::vector_rules rules{
        "AArch64",
        [](const lil::type* t) { return is_legal_vector(t); },
        [](const lil::type* t) { return is_legal_vector(t); },
        c_type,
    };
    return codegen::scalarize_vectors(m, rules);
}

bool needs_frame(const mir::function& f) {
    if (!f.frame_objects().empty() || f.outgoing_args_size() != 0 || !f.saved_registers().empty()) {
        return true;
    }
    auto frame_register = [](reg r) { return r == fp || r == lr || r == sp; };
    for (const mir::block& b : f.blocks()) {
        for (const mir::instr& i : b.instrs) {
            auto o = static_cast<op>(i.op);
            if (o == op::bl || o == op::blr) {
                return true;
            }
            for (const operand& x : i.ops) {
                if ((x.kind == operand_kind::reg_ref && frame_register(x.r)) ||
                    (x.kind == operand_kind::mem &&
                     (x.mem.frame >= 0 || frame_register(x.mem.base)))) {
                    return true;
                }
            }
            if (std::ranges::any_of(i.implicit_uses, frame_register) ||
                std::ranges::any_of(i.implicit_defs, frame_register)) {
                return true;
            }
        }
    }
    return false;
}

void lower_frame(mir::function& f, const compile_options& options) {
    layout_branches(f);
    if (options.optimize && !needs_frame(f)) {
        return; // a leaf that keeps everything in registers: sp and fp stay as they are
    }
    // From sp up: the outgoing stack arguments, the frame objects (smallest first, so that
    // spill slots stay close), then the callee-saved registers right below the saved frame
    // pointer and link register, which fp points at.
    std::vector<mir::frame_object>& objects = f.frame_objects();
    std::vector<usize> order(objects.size());
    std::iota(order.begin(), order.end(), usize{0});
    std::ranges::stable_sort(order, {}, [&](usize n) { return objects[n].size; });
    i64 offset = align_to(static_cast<i64>(f.outgoing_args_size()), 16);
    for (usize n : order) {
        mir::frame_object& o = objects[n];
        offset = align_to(offset, static_cast<i64>(std::clamp<u64>(o.align, 1, 16)));
        o.offset = offset;
        offset += static_cast<i64>(o.size);
    }
    const std::vector<reg>& saved = f.saved_registers();
    i64 frame_size = align_to(offset, 16) + align_to(8 * static_cast<i64>(saved.size()), 16);

    for (mir::block& b : f.blocks()) {
        std::vector<mir::instr> rewritten;
        rewritten.reserve(b.instrs.size());
        for (mir::instr& i : b.instrs) {
            for (operand& o : i.ops) {
                if (o.kind == operand_kind::mem && o.mem.frame >= 0) {
                    o.mem.base = sp;
                    o.mem.disp += static_cast<i32>(objects[static_cast<usize>(o.mem.frame)].offset);
                    o.mem.frame = -1;
                }
            }
            // Loads and stores whose offset no instruction reaches go through frame_scratch.
            auto o = static_cast<op>(i.op);
            if ((o == op::ldr || o == op::str) && i.ops[1].kind == operand_kind::mem &&
                !memory_offset(i.ops[1].mem.disp, i.ops[0].size)) {
                add_address(rewritten, frame_scratch, i.ops[1].mem.base, i.ops[1].mem.disp);
                i.ops[1].mem.base = frame_scratch;
                i.ops[1].mem.disp = 0;
            } else if (o == op::addr && i.ops[1].mem.symbol < 0 &&
                       (i.ops[1].mem.disp <= -(i32{1} << 24) ||
                        i.ops[1].mem.disp >= (i32{1} << 24))) {
                add_address(rewritten, i.ops[0].r, i.ops[1].mem.base, i.ops[1].mem.disp);
                continue;
            }
            rewritten.push_back(std::move(i));
        }
        b.instrs = std::move(rewritten);
    }

    auto saved_slot = [&](usize n) {
        mir::memory m;
        m.base = fp;
        m.disp = static_cast<i32>(-8 * static_cast<i64>(n + 1));
        return operand::mem_ref(m, 8);
    };
    mir::memory push;
    push.base = sp;
    push.disp = -16;
    std::vector<mir::instr> prologue;
    prologue.push_back(make(op::stp_pre, {operand::use_reg(fp, 8), operand::use_reg(lr, 8),
                                          operand::mem_ref(push, 8)}));
    prologue.push_back(make(op::mov, {operand::def_reg(fp, 8), operand::use_reg(sp, 8)}));
    if (frame_size != 0) {
        mir::memory below;
        below.base = sp;
        below.disp = static_cast<i32>(-frame_size);
        if (frame_size < (i64{1} << 24)) {
            u64 high = static_cast<u64>(frame_size) & 0xfff000;
            u64 low = static_cast<u64>(frame_size) & 0xfff;
            for (u64 part : {high, low}) {
                if (part != 0) {
                    prologue.push_back(
                        make(op::sub, {operand::def_reg(sp, 8), operand::use_reg(sp, 8),
                                       operand::immediate(static_cast<i64>(part), 8)}));
                }
            }
        } else {
            prologue.push_back(make(
                op::mov, {operand::def_reg(frame_scratch, 8), operand::immediate(frame_size, 8)}));
            prologue.push_back(make(op::sub, {operand::def_reg(sp, 8), operand::use_reg(sp, 8),
                                              operand::use_reg(frame_scratch, 8)}));
        }
    }
    // Two at a time where the next is of the same kind: saved[n + 1] sits right below saved[n].
    auto pairs_with_next = [&](usize n) {
        return n + 1 < saved.size() && is_fpr(saved[n]) == is_fpr(saved[n + 1]);
    };
    for (usize n = 0; n < saved.size(); ++n) {
        if (pairs_with_next(n)) {
            prologue.push_back(make(op::stp, {operand::use_reg(saved[n + 1], 8),
                                              operand::use_reg(saved[n], 8), saved_slot(n + 1)}));
            ++n;
            continue;
        }
        prologue.push_back(make(op::str, {operand::use_reg(saved[n], 8), saved_slot(n)}));
    }
    auto& entry = f.blocks().front().instrs;
    entry.insert(entry.begin(), prologue.begin(), prologue.end());

    mir::memory pop;
    pop.base = sp;
    pop.disp = 16;
    for (mir::block& b : f.blocks()) {
        std::vector<mir::instr> rewritten;
        for (mir::instr& i : b.instrs) {
            if (static_cast<op>(i.op) == op::ret) {
                for (usize n = 0; n < saved.size(); ++n) {
                    if (pairs_with_next(n)) {
                        rewritten.push_back(
                            make(op::ldp, {operand::def_reg(saved[n + 1], 8),
                                           operand::def_reg(saved[n], 8), saved_slot(n + 1)}));
                        ++n;
                        continue;
                    }
                    rewritten.push_back(
                        make(op::ldr, {operand::def_reg(saved[n], 8), saved_slot(n)}));
                }
                rewritten.push_back(
                    make(op::mov, {operand::def_reg(sp, 8), operand::use_reg(fp, 8)}));
                rewritten.push_back(
                    make(op::ldp_post, {operand::def_reg(fp, 8), operand::def_reg(lr, 8),
                                        operand::mem_ref(pop, 8)}));
            }
            rewritten.push_back(std::move(i));
        }
        b.instrs = std::move(rewritten);
    }
}

std::expected<obj::object_file, std::string> emit_object(const mir::module& m, std::string name,
                                                         const compile_options& options) {
    obj::object_file out;
    out.name = std::move(name);
    out.arch = arch::aarch64;
    // One object symbol per module symbol, so relocations can use the same indices.
    for (const std::string& s : m.symbols()) {
        obj::symbol sym;
        sym.name = s;
        sym.binding = obj::symbol_binding::global;
        out.add_symbol(sym);
    }

    u64 function_align = options.size ? 4 : 16;
    obj::section text{".text", obj::section_kind::text, function_align, {}, 0, {}};
    for (const auto& f : m.functions) {
        auto encoded = encode(*f);
        if (!encoded) {
            return std::unexpected(encoded.error());
        }
        while (text.bytes.size() % function_align != 0) {
            text.bytes.push_back(0);
        }
        u64 start = text.bytes.size();
        for (obj::relocation r : encoded->relocs) {
            r.offset += start;
            text.relocs.push_back(r);
        }
        text.bytes.insert(text.bytes.end(), encoded->code.begin(), encoded->code.end());
        obj::symbol& sym = out.symbols[m.symbol_index(f->name())];
        sym.section = 0;
        sym.value = start;
        sym.size = encoded->code.size();
        sym.type = obj::symbol_type::function;
        sym.binding = f->is_global() ? obj::symbol_binding::global : obj::symbol_binding::local;
    }
    out.add_section(std::move(text));

    struct data_section {
        mir::data_object::kind kind;
        const char* name;
        obj::section_kind section;
    };
    const data_section kinds[] = {
        {mir::data_object::kind::rodata, ".rodata", obj::section_kind::rodata},
        {mir::data_object::kind::relro, ".data.rel.ro", obj::section_kind::data},
        {mir::data_object::kind::data, ".data", obj::section_kind::data},
        {mir::data_object::kind::bss, ".bss", obj::section_kind::bss},
    };
    for (const data_section& k : kinds) {
        obj::section s{k.name, k.section, 1, {}, 0, {}};
        bool any = false;
        u64 size = 0;
        for (const mir::data_object& d : m.data) {
            if (d.section != k.kind) {
                continue;
            }
            any = true;
            s.align = std::max(s.align, d.align);
            size = static_cast<u64>(align_to(static_cast<i64>(size), static_cast<i64>(d.align)));
            obj::symbol& sym = out.symbols[m.symbol_index(d.name)];
            sym.section = static_cast<i32>(out.sections.size());
            sym.value = size;
            sym.size = d.size;
            sym.type = obj::symbol_type::object;
            sym.binding = d.global ? obj::symbol_binding::global : obj::symbol_binding::local;
            if (k.section != obj::section_kind::bss) {
                s.bytes.resize(size, 0);
                s.bytes.insert(s.bytes.end(), d.bytes.begin(), d.bytes.end());
                for (const auto& p : d.pointers) {
                    s.relocs.push_back(
                        {size + p.offset, p.symbol, obj::reloc_kind::abs64, p.addend});
                }
            }
            size += d.size;
        }
        if (any) {
            if (k.section == obj::section_kind::bss) {
                s.bss_size = size;
            }
            out.add_section(std::move(s));
        }
    }
    return out;
}

std::expected<obj::object_file, std::string> compile(lil::module& m,
                                                     const compile_options& options) {
    if (auto scalarized = scalarize_vectors(m); !scalarized) {
        return std::unexpected(scalarized.error());
    }
    if (auto widened = codegen::lower_wide_integers(m); !widened) {
        return std::unexpected(widened.error());
    }
    legalize_vectors(m);
    auto machine = select_instructions(m, options);
    if (!machine) {
        return std::unexpected(machine.error());
    }
    for (auto& f : machine->functions) {
        auto r = options.optimize ? mir::allocate_registers_linear(*f, registers())
                                  : mir::allocate_registers_fast(*f, registers());
        if (!r) {
            return fail("in function '@" + f->name() + "': " + r.error());
        }
        if (options.optimize) {
            optimize_machine_code(*f, options);
        }
        lower_frame(*f, options);
    }
    if (options.optimize && options.size) {
        outline_machine_code(*machine);
    }
    return emit_object(*machine, std::string(m.name()), options);
}

obj::object_file linux_runtime(std::string_view main_symbol, bool with_libc, bool memory_runtime) {
    mir::module m;
    auto add = [&](const char* name, std::vector<mir::instr> code) {
        m.symbol(name);
        auto f = std::make_unique<mir::function>(name);
        f->add_block("entry");
        f->blocks()[0].instrs = std::move(code);
        m.functions.push_back(std::move(f));
    };
    auto r64 = [](reg r) { return operand::use_reg(r, 8); };
    auto d64 = [](reg r) { return operand::def_reg(r, 8); };
    auto k = [](i64 value) { return operand::immediate(value, 8); };
    auto syscall = [&](i64 number) {
        return std::vector<mir::instr>{make(op::mov, {d64(x(8)), k(number)}),
                                       make(op::svc, {k(0)})};
    };
    mir::memory at_sp;
    at_sp.base = sp;
    mir::memory after_argc = at_sp;
    after_argc.disp = 8;

    // The kernel starts a process with sp 16-byte aligned, argc at [sp] and argv right above.
    std::vector<mir::instr> start = {
        make(op::mov, {d64(fp), k(0)}),
        make(op::mov, {d64(lr), k(0)}),
    };
    if (memory_runtime) {
        // x0 holds the dynamic linker's exit function (in a dynamic executable), which the
        // call must not lose.
        start.push_back(make(op::mov, {d64(x(19)), r64(x(0))}));
        start.push_back(make(op::bl, {operand::symbol_ref(m.symbol("alpine_rt_memory_init"))}));
        start.push_back(make(op::mov, {d64(x(0)), r64(x(19))}));
    }
    if (with_libc) {
        // As glibc's crt1.o does: __libc_start_main(main, argc, argv, init, fini, rtld_fini,
        // stack_end) sets up the C library, calls main, and exits through exit().
        mir::memory main_address;
        main_address.symbol = static_cast<i32>(m.symbol(main_symbol));
        std::vector<mir::instr> run_main = {
            make(op::mov, {d64(x(5)), r64(x(0))}),
            make(op::ldr, {d64(x(1)), operand::mem_ref(at_sp, 8)}),
            make(op::addr, {d64(x(2)), operand::mem_ref(after_argc, 8)}),
            make(op::mov, {d64(x(6)), r64(sp)}),
            make(op::addr, {d64(x(0)), operand::mem_ref(main_address, 8)}),
            make(op::mov, {d64(x(3)), k(0)}),
            make(op::mov, {d64(x(4)), k(0)}),
            make(op::bl, {operand::symbol_ref(m.symbol("__libc_start_main"))}),
        };
        start.insert(start.end(), run_main.begin(), run_main.end());
    } else {
        std::vector<mir::instr> run_main = {
            make(op::ldr, {d64(x(0)), operand::mem_ref(at_sp, 8)}),
            make(op::addr, {d64(x(1)), operand::mem_ref(after_argc, 8)}),
            make(op::bl, {operand::symbol_ref(m.symbol(main_symbol))}),
        };
        start.insert(start.end(), run_main.begin(), run_main.end());
        for (mir::instr& i : syscall(94)) { // exit_group(main's result)
            start.push_back(std::move(i));
        }
    }
    start.push_back(make(op::brk, {k(1000)}));
    add("_start", std::move(start));

    auto with = [](std::vector<mir::instr> first, std::vector<mir::instr> then) {
        first.insert(first.end(), then.begin(), then.end());
        return first;
    };
    // i64 alpine_rt_write(i32 fd, ptr buffer, i64 length)
    add("alpine_rt_write", with(syscall(64), {make(op::ret, {})}));
    // never alpine_rt_exit(i32 code)
    add("alpine_rt_exit", with(syscall(94), {make(op::brk, {k(1000)})}));
    // i64 alpine_rt_mmap(i64 address, i64 length, i32 protection, i32 flags): an anonymous
    // mapping (fd -1, offset 0). The kernel reads protection and flags as 64-bit values, so
    // they are zero-extended first.
    add("alpine_rt_mmap",
        with(
            {
                make(op::mov, {operand::def_reg(x(2), 4), operand::use_reg(x(2), 4)}),
                make(op::mov, {operand::def_reg(x(3), 4), operand::use_reg(x(3), 4)}),
                make(op::mov, {d64(x(4)), k(-1)}),
                make(op::mov, {d64(x(5)), k(0)}),
            },
            with(syscall(222), {make(op::ret, {})})));
    // i32 alpine_rt_madvise(i64 address, i64 length, i32 advice)
    add("alpine_rt_madvise", with(syscall(233), {make(op::ret, {})}));
    auto object = emit_object(m, "alpine-rt");
    ALPINE_ASSERT(object.has_value());
    return std::move(*object);
}

} // namespace alpine::aarch64
