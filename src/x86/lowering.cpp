#include "alpine/x86/codegen.hpp"
#include "alpine/x86/encoder.hpp"
#include "alpine/x86/x86.hpp"

#include <algorithm>
#include <optional>
#include <unordered_map>

namespace alpine::x86 {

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

} // namespace

std::expected<void, std::string> allocate_registers_fast(mir::function& f) {
    constexpr reg scratch[] = {r10, r11};
    constexpr reg scratch_xmm[] = {xmm(14), xmm(15)};
    std::vector<i32> slots(f.vreg_count(), -1);
    // Whole vectors take 16 or 32-byte slots; everything else 8.
    auto spill_size = [&](reg v) -> u8 { return f.vreg_size(v) >= 16 ? f.vreg_size(v) : 8; };
    auto slot_of = [&](reg v) {
        i32& s = slots[v - mir::first_virtual];
        if (s < 0) {
            s = f.add_frame_object(spill_size(v), std::min<u8>(spill_size(v), 16));
        }
        return s;
    };
    auto slot_memory = [&](reg v) {
        mir::memory m;
        m.frame = slot_of(v);
        return operand::mem_ref(m, spill_size(v));
    };

    for (mir::block& b : f.blocks()) {
        std::vector<mir::instr> rewritten;
        rewritten.reserve(b.instrs.size() * 2);
        for (mir::instr& i : b.instrs) {
            std::vector<std::pair<reg, reg>> assigned; // virtual -> scratch
            std::vector<reg> loads;
            std::vector<reg> stores;
            auto assign = [&](reg v) -> std::expected<reg, std::string> {
                for (const auto& [virt, phys] : assigned) {
                    if (virt == v) {
                        return phys;
                    }
                }
                bool x = f.vreg_class(v) == xmm_class;
                usize same = 0;
                for (const auto& [virt, phys] : assigned) {
                    same += (f.vreg_class(virt) == xmm_class) == x ? 1 : 0;
                }
                if (same == std::size(scratch)) {
                    return fail("an instruction uses more than two virtual registers");
                }
                reg phys = x ? scratch_xmm[same] : scratch[same];
                assigned.emplace_back(v, phys);
                return phys;
            };
            for (operand& o : i.ops) {
                if (o.kind == operand_kind::reg_ref && mir::is_virtual(o.r)) {
                    reg v = o.r;
                    auto phys = assign(v);
                    if (!phys) {
                        return std::unexpected(phys.error());
                    }
                    if (o.use && std::ranges::find(loads, v) == loads.end()) {
                        loads.push_back(v);
                    }
                    if (o.def && std::ranges::find(stores, v) == stores.end()) {
                        stores.push_back(v);
                    }
                    o.r = *phys;
                } else if (o.kind == operand_kind::mem) {
                    for (reg* r : {&o.mem.base, &o.mem.index}) {
                        if (mir::is_virtual(*r)) {
                            reg v = *r;
                            auto phys = assign(v);
                            if (!phys) {
                                return std::unexpected(phys.error());
                            }
                            if (std::ranges::find(loads, v) == loads.end()) {
                                loads.push_back(v);
                            }
                            *r = *phys;
                        }
                    }
                }
            }
            auto scratch_of = [&](reg v) {
                for (const auto& [virt, phys] : assigned) {
                    if (virt == v) {
                        return phys;
                    }
                }
                return mir::no_reg;
            };
            auto move_op = [&](reg v) {
                return spill_size(v) >= 16            ? op::movups
                       : f.vreg_class(v) == xmm_class ? op::movq
                                                      : op::mov;
            };
            for (reg v : loads) {
                rewritten.push_back(make(
                    move_op(v), {operand::def_reg(scratch_of(v), spill_size(v)), slot_memory(v)}));
            }
            rewritten.push_back(std::move(i));
            for (reg v : stores) {
                rewritten.push_back(make(
                    move_op(v), {slot_memory(v), operand::use_reg(scratch_of(v), spill_size(v))}));
            }
        }
        b.instrs = std::move(rewritten);
    }
    return {};
}

/// Lets blocks fall through to the next one: a jmp to the next block goes, and "jcc next;
/// jmp other" becomes "jncc other".
void layout_branches(mir::function& f) {
    auto& blocks = f.blocks();
    auto targets = [](const mir::instr& i, u32 block) {
        return i.ops.size() == 1 && i.ops[0].kind == operand_kind::block &&
               i.ops[0].imm == static_cast<i64>(block);
    };
    // Branches to a block that only jumps on (or is empty and falls through) go straight to
    // where it leads: edge blocks whose moves the register allocator removed become nothing.
    auto forward = [&](usize b) -> std::optional<usize> {
        const auto& code = blocks[b].instrs;
        if (code.empty()) {
            return b + 1 < blocks.size() ? std::optional<usize>(b + 1) : std::nullopt;
        }
        if (code.size() == 1 && static_cast<op>(code[0].op) == op::jmp && code[0].ops.size() == 1 &&
            code[0].ops[0].kind == operand_kind::block) {
            return static_cast<usize>(code[0].ops[0].imm);
        }
        return std::nullopt;
    };
    auto destination = [&](usize b) {
        // Follow at most as many hops as there are blocks, so a cycle of jumps stops.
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
            auto o = static_cast<op>(i.op);
            if ((o == op::jmp || o == op::jcc) && i.ops.size() == 1 &&
                i.ops[0].kind == operand_kind::block) {
                i.ops[0].imm = static_cast<i64>(destination(static_cast<usize>(i.ops[0].imm)));
            }
        }
    }
    for (usize b = 0; b + 1 < blocks.size(); ++b) {
        auto& code = blocks[b].instrs;
        auto next = static_cast<u32>(b + 1);
        if (!code.empty() && static_cast<op>(code.back().op) == op::jmp &&
            targets(code.back(), next)) {
            code.pop_back();
        } else if (code.size() >= 2 && static_cast<op>(code.back().op) == op::jmp &&
                   static_cast<op>(code[code.size() - 2].op) == op::jcc &&
                   targets(code[code.size() - 2], next)) {
            mir::instr& jcc = code[code.size() - 2];
            jcc.cond = static_cast<u8>(invert(static_cast<cond>(jcc.cond)));
            jcc.ops = code.back().ops;
            code.pop_back();
        }
    }
}

void lower_frame(mir::function& f) {
    layout_branches(f);
    // Below the saved rbp come the callee-saved registers the function uses (pushed, which
    // the processor's stack engine handles cheaply), then the frame objects, then the outgoing
    // stack arguments at the bottom.
    const std::vector<reg>& saved = f.saved_registers();
    i64 pushed = 8 * static_cast<i64>(saved.size());
    i64 offset = pushed;
    for (mir::frame_object& o : f.frame_objects()) {
        offset = align_to(offset + static_cast<i64>(o.size),
                          static_cast<i64>(std::max<u64>(o.align, 1)));
        o.offset = -offset;
    }
    // rsp is 16-byte aligned after `push rbp`; keep it so after the pushes and the frame.
    i64 frame_size = align_to(offset + static_cast<i64>(f.outgoing_args_size()), 16) - pushed;

    for (mir::block& b : f.blocks()) {
        for (mir::instr& i : b.instrs) {
            for (operand& o : i.ops) {
                if (o.kind == operand_kind::mem && o.mem.frame >= 0) {
                    o.mem.base = rbp;
                    o.mem.disp +=
                        static_cast<i32>(f.frame_objects()[static_cast<usize>(o.mem.frame)].offset);
                    o.mem.frame = -1;
                }
            }
        }
    }

    std::vector<mir::instr> prologue;
    prologue.push_back(make(op::push, {operand::use_reg(rbp, 8)}));
    prologue.push_back(make(op::mov, {operand::def_reg(rbp, 8), operand::use_reg(rsp, 8)}));
    for (reg r : saved) {
        prologue.push_back(make(op::push, {operand::use_reg(r, 8)}));
    }
    if (frame_size != 0) {
        prologue.push_back(
            make(op::sub, {operand::use_def_reg(rsp, 8), operand::immediate(frame_size, 8)}));
    }
    auto& entry = f.blocks().front().instrs;
    entry.insert(entry.begin(), prologue.begin(), prologue.end());

    // A function that uses ymm registers clears their high halves before it calls or returns,
    // so that legacy SSE code elsewhere does not pay for keeping them.
    bool ymm = std::ranges::any_of(f.blocks(), [](const mir::block& b) {
        return std::ranges::any_of(b.instrs, [](const mir::instr& i) {
            return std::ranges::any_of(i.ops, [](const operand& o) {
                return (o.kind == operand_kind::reg_ref || o.kind == operand_kind::mem) &&
                       o.size == 32;
            });
        });
    });

    for (mir::block& b : f.blocks()) {
        std::vector<mir::instr> rewritten;
        for (mir::instr& i : b.instrs) {
            auto o = static_cast<op>(i.op);
            if (ymm && (o == op::ret || o == op::call)) {
                rewritten.push_back(make(op::vzeroupper, {}));
            }
            if (o == op::ret) {
                if (saved.empty()) {
                    rewritten.push_back(
                        make(op::mov, {operand::def_reg(rsp, 8), operand::use_reg(rbp, 8)}));
                } else {
                    if (frame_size != 0) {
                        mir::memory m;
                        m.base = rbp;
                        m.disp = static_cast<i32>(-pushed);
                        rewritten.push_back(
                            make(op::lea, {operand::def_reg(rsp, 8), operand::mem_ref(m, 8)}));
                    }
                    for (usize n = saved.size(); n-- > 0;) {
                        rewritten.push_back(make(op::pop, {operand::def_reg(saved[n], 8)}));
                    }
                }
                rewritten.push_back(make(op::pop, {operand::def_reg(rbp, 8)}));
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
    // One object symbol per module symbol, so relocations can use the same indices.
    for (const std::string& s : m.symbols()) {
        obj::symbol sym;
        sym.name = s;
        sym.binding = obj::symbol_binding::global;
        out.add_symbol(sym);
    }

    obj::section text{".text", obj::section_kind::text, options.size ? 1U : 16U, {}, 0, {}};
    for (const auto& f : m.functions) {
        auto encoded = encode(*f);
        if (!encoded) {
            return std::unexpected(encoded.error());
        }
        while (!options.size && text.bytes.size() % 16 != 0) {
            text.bytes.push_back(0xcc);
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
    bool optimize = options.optimize;
    if (auto scalarized = scalarize_vectors(m); !scalarized) {
        return std::unexpected(scalarized.error());
    }
    legalize_vectors(m);
    auto machine = select_instructions(m, options);
    if (!machine) {
        return std::unexpected(machine.error());
    }
    for (auto& f : machine->functions) {
        auto r = optimize ? allocate_registers_linear(*f) : allocate_registers_fast(*f);
        if (!r) {
            return fail("in function '@" + f->name() + "': " + r.error());
        }
        if (optimize) {
            optimize_machine_code(*f, options);
            if (options.schedule && !options.size) {
                schedule_machine_code(*f);
            }
        }
        lower_frame(*f);
    }
    if (optimize && options.size) {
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
    mir::memory at_rsp;
    at_rsp.base = rsp;
    mir::memory after_argc = at_rsp;
    after_argc.disp = 8;
    // The memory runtime starts before anything else; rdx (the dynamic linker's exit
    // function) lives in r12, which the call keeps.
    std::vector<mir::instr> start;
    if (memory_runtime) {
        start = {
            make(op::mov, {operand::def_reg(reg_of(gpr::r12), 8), operand::use_reg(rdx, 8)}),
            make(op::call, {operand::symbol_ref(m.symbol("alpine_rt_memory_init"))}),
            make(op::mov, {operand::def_reg(rdx, 8), operand::use_reg(reg_of(gpr::r12), 8)}),
        };
    }
    auto with_start = [&](std::vector<mir::instr> code) {
        std::vector<mir::instr> all = start;
        all.insert(all.end(), code.begin(), code.end());
        return all;
    };
    if (with_libc) {
        // As glibc's crt1.o does: __libc_start_main(main, argc, argv, init, fini, rtld_fini,
        // stack_end) sets up the C library, calls main, and exits through exit().
        mir::memory main_address;
        main_address.symbol = static_cast<i32>(m.symbol(main_symbol));
        add("_start",
            with_start({
                make(op::xor_, {operand::use_def_reg(rbp, 4), operand::use_reg(rbp, 4)}),
                make(op::mov, {operand::def_reg(r9, 8), operand::use_reg(rdx, 8)}),
                make(op::pop, {operand::def_reg(rsi, 8)}),
                make(op::mov, {operand::def_reg(rdx, 8), operand::use_reg(rsp, 8)}),
                make(op::and_, {operand::use_def_reg(rsp, 8), operand::immediate(-16, 8)}),
                make(op::push, {operand::use_reg(rax, 8)}),
                make(op::push, {operand::use_reg(rsp, 8)}),
                make(op::xor_, {operand::use_def_reg(r8, 4), operand::use_reg(r8, 4)}),
                make(op::xor_, {operand::use_def_reg(rcx, 4), operand::use_reg(rcx, 4)}),
                make(op::lea, {operand::def_reg(rdi, 8), operand::mem_ref(main_address, 8)}),
                make(op::call, {operand::symbol_ref(m.symbol("__libc_start_main"))}),
                make(op::ud2, {}),
            }));
    } else {
        // The kernel starts a process with argc at [rsp] and argv right above it.
        add("_start",
            with_start({
                make(op::xor_, {operand::use_def_reg(rbp, 4), operand::use_reg(rbp, 4)}),
                make(op::mov, {operand::def_reg(rdi, 8), operand::mem_ref(at_rsp, 8)}),
                make(op::lea, {operand::def_reg(rsi, 8), operand::mem_ref(after_argc, 8)}),
                make(op::and_, {operand::use_def_reg(rsp, 8), operand::immediate(-16, 8)}),
                make(op::call, {operand::symbol_ref(m.symbol(main_symbol))}),
                make(op::mov, {operand::def_reg(rdi, 4), operand::use_reg(rax, 4)}),
                make(op::mov, {operand::def_reg(rax, 4), operand::immediate(231, 4)}), // exit_group
                make(op::syscall, {}),
                make(op::ud2, {}),
            }));
    }
    // i64 alpine_rt_write(i32 fd, ptr buffer, i64 length)
    add("alpine_rt_write", {
                               make(op::mov, {operand::def_reg(rax, 4), operand::immediate(1, 4)}),
                               make(op::syscall, {}),
                               make(op::ret, {}),
                           });
    // never alpine_rt_exit(i32 code)
    add("alpine_rt_exit", {
                              make(op::mov, {operand::def_reg(rax, 4), operand::immediate(231, 4)}),
                              make(op::syscall, {}),
                              make(op::ud2, {}),
                          });
    // i64 alpine_rt_mmap(i64 address, i64 length, i32 protection, i32 flags): an anonymous
    // mapping (fd -1, offset 0). The kernel takes the fourth argument in r10.
    add("alpine_rt_mmap",
        {
            make(op::mov, {operand::def_reg(r10, 8), operand::use_reg(rcx, 8)}),
            make(op::mov, {operand::def_reg(r8, 8), operand::immediate(-1, 8)}),
            make(op::xor_, {operand::use_def_reg(r9, 4), operand::use_reg(r9, 4)}),
            make(op::mov, {operand::def_reg(rax, 4), operand::immediate(9, 4)}),
            make(op::syscall, {}),
            make(op::ret, {}),
        });
    // i32 alpine_rt_madvise(i64 address, i64 length, i32 advice)
    add("alpine_rt_madvise",
        {
            make(op::mov, {operand::def_reg(rax, 4), operand::immediate(28, 4)}),
            make(op::syscall, {}),
            make(op::ret, {}),
        });
    auto object = emit_object(m, "alpine-rt");
    ALPINE_ASSERT(object.has_value());
    return std::move(*object);
}

} // namespace alpine::x86
