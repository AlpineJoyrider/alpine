// The O1 register allocator: linear scan over live intervals (Poletto and Sarkar).
//
// Each virtual register gets one interval, the hull of every point where it is live, computed
// from block-level liveness. Physical registers that instructions name (argument and return
// registers, rax and rdx around division, rcx for shifts, and everything a call clobbers) form
// fixed ranges that an interval must not overlap. Intervals that find no register are spilled
// to a stack slot for their whole life and go through the scratch registers r10 and r11
// (xmm14 and xmm15 for the xmm class), as in the O0 allocator. Callee-saved registers that
// get used are saved by frame lowering.

#include "alpine/x86/codegen.hpp"
#include "alpine/x86/x86.hpp"

#include <algorithm>
#include <array>
#include <map>
#include <span>
#include <vector>

namespace alpine::x86 {

namespace {

using mir::operand;
using mir::operand_kind;
using mir::reg;

/// Allocatable registers, caller-saved first (they cost nothing to use), then callee-saved.
/// rsp and rbp hold the frame; r10 and r11 are the scratch registers for spilled values.
constexpr std::array<reg, 12> allocatable = {rax,
                                             rcx,
                                             rdx,
                                             rsi,
                                             rdi,
                                             r8,
                                             r9,
                                             rbx,
                                             reg_of(gpr::r12),
                                             reg_of(gpr::r13),
                                             reg_of(gpr::r14),
                                             reg_of(gpr::r15)};

/// Allocatable xmm registers: all caller-saved in SysV; xmm14 and xmm15 are the scratch
/// registers for spilled values.
constexpr std::array<reg, 14> allocatable_xmm = {xmm(0),  xmm(1),  xmm(2),  xmm(3), xmm(4),
                                                 xmm(5),  xmm(6),  xmm(7),  xmm(8), xmm(9),
                                                 xmm(10), xmm(11), xmm(12), xmm(13)};

bool callee_saved(reg r) {
    return r == rbx || r == reg_of(gpr::r12) || r == reg_of(gpr::r13) || r == reg_of(gpr::r14) ||
           r == reg_of(gpr::r15);
}

bool ends_block(const mir::instr& i) {
    auto o = static_cast<op>(i.op);
    return o == op::jmp || o == op::ret || o == op::ud2;
}

/// Calls each register an instruction reads (use) or writes (def), explicit or implicit.
template <class Use, class Def>
void visit_regs(const mir::instr& i, Use&& on_use, Def&& on_def) {
    for (const operand& o : i.ops) {
        if (o.kind == operand_kind::reg_ref) {
            if (o.use) {
                on_use(o.r);
            }
        } else if (o.kind == operand_kind::mem) {
            if (o.mem.base != mir::no_reg) {
                on_use(o.mem.base);
            }
            if (o.mem.index != mir::no_reg) {
                on_use(o.mem.index);
            }
        }
    }
    for (reg r : i.implicit_uses) {
        on_use(r);
    }
    for (const operand& o : i.ops) {
        if (o.kind == operand_kind::reg_ref && o.def) {
            on_def(o.r);
        }
    }
    for (reg r : i.implicit_defs) {
        on_def(r);
    }
}

struct range {
    u32 start;
    u32 end; ///< Inclusive.
};

/// A virtual register's lifetime: the ranges where it is live, with holes between them.
struct interval {
    reg v = mir::no_reg;
    std::vector<range> ranges; ///< Sorted and disjoint.
    double weight = 0;         ///< Spill cost: uses and definitions, more inside loops.
    reg hint = mir::no_reg;

    [[nodiscard]] u32 start() const { return ranges.front().start; }
};

class linear_scan {
public:
    explicit linear_scan(mir::function& f) : f_(f) {}

    std::expected<void, std::string> run() {
        number();
        liveness();
        build_intervals();
        allocate();
        return rewrite();
    }

private:
    /// What occupies a physical register over a range: a virtual register, or nothing for a
    /// fixed use of the physical register itself.
    struct occupant {
        u32 end;
        interval* owner;
    };

    mir::function& f_;
    std::vector<u32> first_; ///< Index of each block's first instruction.
    std::vector<u32> count_; ///< Instructions in each block.
    std::vector<std::vector<u32>> succ_;
    std::vector<bool> in_loop_;
    /// A set of virtual register indexes, 64 to a word, for the liveness data flow.
    struct reg_set {
        std::vector<u64> words;
        explicit reg_set(usize n = 0) : words((n + 63) / 64) {}
        [[nodiscard]] bool test(usize i) const { return (words[i / 64] >> (i % 64) & 1) != 0; }
        void set(usize i) { words[i / 64] |= u64{1} << (i % 64); }
    };
    std::vector<reg_set> live_in_;
    std::vector<reg_set> live_out_;
    std::vector<interval> intervals_;
    std::map<reg, std::multimap<u32, occupant>> occupied_; ///< By start position.
    std::vector<reg> assigned_; ///< By virtual register index: physical register or none.
    std::vector<i32> slot_;     ///< By virtual register index: spill slot or -1.

    [[nodiscard]] usize vindex(reg v) const { return v - mir::first_virtual; }

    // Positions: instruction n reads at 2n and writes at 2n + 1.
    void number() {
        u32 n = 0;
        auto& blocks = f_.blocks();
        for (usize b = 0; b < blocks.size(); ++b) {
            first_.push_back(n);
            count_.push_back(static_cast<u32>(blocks[b].instrs.size()));
            n += static_cast<u32>(blocks[b].instrs.size());
            std::vector<u32> s;
            for (const mir::instr& i : blocks[b].instrs) {
                for (const operand& o : i.ops) {
                    if (o.kind == operand_kind::block) {
                        s.push_back(static_cast<u32>(o.imm));
                    }
                }
            }
            if ((blocks[b].instrs.empty() || !ends_block(blocks[b].instrs.back())) &&
                b + 1 < blocks.size()) {
                s.push_back(static_cast<u32>(b + 1)); // falls through
            }
            succ_.push_back(std::move(s));
        }
        // A block is in a loop when it can reach itself.
        usize nb = blocks.size();
        in_loop_.assign(nb, false);
        for (usize b = 0; b < nb; ++b) {
            std::vector<bool> seen(nb, false);
            std::vector<u32> stack(succ_[b].begin(), succ_[b].end());
            while (!stack.empty() && !in_loop_[b]) {
                u32 x = stack.back();
                stack.pop_back();
                if (x == b) {
                    in_loop_[b] = true;
                } else if (!seen[x]) {
                    seen[x] = true;
                    stack.insert(stack.end(), succ_[x].begin(), succ_[x].end());
                }
            }
        }
    }

    [[nodiscard]] u32 block_start(usize b) const { return 2 * first_[b]; }
    [[nodiscard]] u32 block_end(usize b) const {
        return count_[b] == 0 ? 2 * first_[b] : 2 * (first_[b] + count_[b] - 1) + 1;
    }

    void liveness() {
        usize nb = f_.blocks().size();
        usize nv = f_.vreg_count();
        std::vector<reg_set> gen(nb, reg_set(nv));
        std::vector<reg_set> kill(nb, reg_set(nv));
        for (usize b = 0; b < nb; ++b) {
            for (const mir::instr& i : f_.blocks()[b].instrs) {
                visit_regs(
                    i,
                    [&](reg r) {
                        if (mir::is_virtual(r) && !kill[b].test(vindex(r))) {
                            gen[b].set(vindex(r));
                        }
                    },
                    [&](reg r) {
                        if (mir::is_virtual(r)) {
                            kill[b].set(vindex(r));
                        }
                    });
            }
        }
        live_in_.assign(nb, reg_set(nv));
        live_out_.assign(nb, reg_set(nv));
        usize nw = live_in_.empty() ? 0 : live_in_[0].words.size();
        for (bool changed = true; changed;) {
            changed = false;
            for (usize b = nb; b-- > 0;) {
                std::vector<u64>& out = live_out_[b].words;
                for (u32 s : succ_[b]) {
                    const std::vector<u64>& in = live_in_[s].words;
                    for (usize w = 0; w < nw; ++w) {
                        u64 merged = out[w] | in[w];
                        changed = changed || merged != out[w];
                        out[w] = merged;
                    }
                }
                std::vector<u64>& in = live_in_[b].words;
                for (usize w = 0; w < nw; ++w) {
                    u64 next = gen[b].words[w] | (out[w] & ~kill[b].words[w]);
                    changed = changed || next != in[w];
                    in[w] = next;
                }
            }
        }
    }

    void add_range(reg v, u32 start, u32 end) {
        intervals_[vindex(v)].ranges.push_back({start, end});
    }

    void build_intervals() {
        usize nv = f_.vreg_count();
        intervals_.assign(nv, {});
        for (usize v = 0; v < nv; ++v) {
            intervals_[v].v = mir::first_virtual + static_cast<reg>(v);
        }
        auto& blocks = f_.blocks();
        for (usize b = 0; b < blocks.size(); ++b) {
            // Virtual registers: walk the block backwards. live_end[v] is where v's current
            // range ends, or ~0 when v is not live.
            std::map<reg, u32> live_end;
            for (usize v = 0; v < nv; ++v) {
                if (live_out_[b].test(v)) {
                    live_end[mir::first_virtual + static_cast<reg>(v)] = block_end(b);
                }
            }
            double weight = in_loop_[b] ? 10.0 : 1.0;
            for (u32 k = count_[b]; k-- > 0;) {
                const mir::instr& i = blocks[b].instrs[k];
                u32 n = first_[b] + k;
                std::vector<reg> uses;
                std::vector<reg> defs;
                visit_regs(
                    i,
                    [&](reg r) {
                        if (mir::is_virtual(r)) {
                            uses.push_back(r);
                        }
                    },
                    [&](reg r) {
                        if (mir::is_virtual(r)) {
                            defs.push_back(r);
                        }
                    });
                for (reg r : defs) {
                    intervals_[vindex(r)].weight += weight;
                    auto it = live_end.find(r);
                    if (it != live_end.end()) {
                        add_range(r, 2 * n + 1, it->second);
                        live_end.erase(it);
                    } else {
                        add_range(r, 2 * n + 1, 2 * n + 1); // never read
                    }
                }
                for (reg r : uses) {
                    intervals_[vindex(r)].weight += weight;
                    live_end.try_emplace(r, 2 * n);
                }
            }
            for (const auto& [r, e] : live_end) {
                add_range(r, block_start(b), e);
            }
            // Physical registers: a fixed range from each definition to its last use in the
            // block (instruction selection keeps them local, apart from the arguments at the
            // function's entry).
            std::map<reg, range> open;
            auto close = [&](reg r, range rg) {
                occupied_[r].emplace(rg.start, occupant{rg.end, nullptr});
            };
            for (u32 k = 0; k < count_[b]; ++k) {
                const mir::instr& i = blocks[b].instrs[k];
                u32 n = first_[b] + k;
                visit_regs(
                    i,
                    [&](reg r) {
                        if (mir::is_physical(r) && r != rsp && r != rbp) {
                            auto it = open.find(r);
                            if (it == open.end()) {
                                open.emplace(r, range{block_start(b), 2 * n}); // live in
                            } else {
                                it->second.end = 2 * n;
                            }
                        }
                    },
                    [&](reg r) {
                        if (mir::is_physical(r) && r != rsp && r != rbp) {
                            if (auto it = open.find(r); it != open.end()) {
                                close(r, it->second);
                            }
                            open[r] = range{2 * n + 1, 2 * n + 1};
                        }
                    });
                // Hints: a copy prefers the register on its other side.
                if (is_copy(i) && i.ops[0].kind == operand_kind::reg_ref &&
                    i.ops[1].kind == operand_kind::reg_ref) {
                    reg dst = i.ops[0].r;
                    reg src = i.ops[1].r;
                    if (mir::is_virtual(dst) && intervals_[vindex(dst)].hint == mir::no_reg) {
                        intervals_[vindex(dst)].hint = src;
                    }
                    if (mir::is_virtual(src) && mir::is_physical(dst) &&
                        intervals_[vindex(src)].hint == mir::no_reg) {
                        intervals_[vindex(src)].hint = dst;
                    }
                }
            }
            for (const auto& [r, rg] : open) {
                close(r, rg);
            }
        }
        // Sort and merge touching ranges.
        for (interval& it : intervals_) {
            std::ranges::sort(it.ranges, {}, &range::start);
            std::vector<range> merged;
            for (const range& r : it.ranges) {
                if (!merged.empty() && r.start <= merged.back().end + 1) {
                    merged.back().end = std::max(merged.back().end, r.end);
                } else {
                    merged.push_back(r);
                }
            }
            it.ranges = std::move(merged);
        }
    }

    /// The occupants of p that overlap any range of it.
    std::vector<std::multimap<u32, occupant>::iterator> conflicts(reg p, const interval& it) {
        std::vector<std::multimap<u32, occupant>::iterator> found;
        auto& occ = occupied_[p];
        auto note = [&](std::multimap<u32, occupant>::iterator o) {
            if (std::ranges::find(found, o) == found.end()) {
                found.push_back(o);
            }
        };
        for (const range& r : it.ranges) {
            // Occupants of one register are disjoint: only the last one starting before r can
            // reach into it, and then those that start inside it.
            auto o = occ.lower_bound(r.start);
            if (o != occ.begin()) {
                auto before = std::prev(o);
                if (before->second.end >= r.start) {
                    note(before);
                }
            }
            for (; o != occ.end() && o->first <= r.end; ++o) {
                note(o);
            }
        }
        return found;
    }

    void occupy(reg p, interval& it) {
        for (const range& r : it.ranges) {
            occupied_[p].emplace(r.start, occupant{r.end, &it});
        }
        assigned_[vindex(it.v)] = p;
    }

    /// A register-to-register copy within one class.
    /// Bytes of a virtual register's spill slot: 16 for whole vectors, else 8.
    [[nodiscard]] u8 spill_size(reg v) const { return f_.vreg_size(v) >= 16 ? f_.vreg_size(v) : 8; }
    [[nodiscard]] u8 spill_align(reg v) const { return std::min<u8>(spill_size(v), 16); }

    [[nodiscard]] bool is_copy(const mir::instr& i) const {
        auto o = static_cast<op>(i.op);
        if ((o != op::mov && o != op::movq && o != op::movups) || i.ops.size() != 2 ||
            i.ops[0].kind != operand_kind::reg_ref || i.ops[1].kind != operand_kind::reg_ref) {
            return false;
        }
        return holds_xmm(f_, i.ops[0].r) == holds_xmm(f_, i.ops[1].r);
    }

    void allocate() {
        usize nv = f_.vreg_count();
        assigned_.assign(nv, mir::no_reg);
        slot_.assign(nv, -1);
        std::vector<interval*> order;
        for (interval& it : intervals_) {
            if (!it.ranges.empty()) {
                order.push_back(&it);
            }
        }
        std::ranges::sort(order, [](const interval* a, const interval* b) {
            return a->start() != b->start() ? a->start() < b->start() : a->v < b->v;
        });
        for (interval* it : order) {
            reg hint = it->hint;
            if (mir::is_virtual(hint)) {
                hint = assigned_[vindex(hint)];
            }
            bool xmm_class_reg = f_.vreg_class(it->v) == xmm_class;
            std::span<const reg> pool = xmm_class_reg ? std::span<const reg>(allocatable_xmm)
                                                      : std::span<const reg>(allocatable);
            std::vector<reg> candidates;
            if (std::ranges::find(pool, hint) != pool.end()) {
                candidates.push_back(hint);
            }
            candidates.insert(candidates.end(), pool.begin(), pool.end());
            // A free register, or else the cheapest set of virtual registers to evict.
            reg best = mir::no_reg;
            double best_cost = it->weight;
            for (reg p : candidates) {
                auto found = conflicts(p, *it);
                if (found.empty()) {
                    best = p;
                    best_cost = -1;
                    break;
                }
                double cost = 0;
                for (auto o : found) {
                    cost += o->second.owner == nullptr ? 1e300 : o->second.owner->weight;
                }
                if (cost < best_cost) {
                    best = p;
                    best_cost = cost;
                }
            }
            if (best == mir::no_reg) {
                spill(*it);
                continue;
            }
            if (best_cost >= 0) {
                std::vector<interval*> evicted;
                for (auto o : conflicts(best, *it)) {
                    if (std::ranges::find(evicted, o->second.owner) == evicted.end()) {
                        evicted.push_back(o->second.owner);
                    }
                }
                for (interval* e : evicted) {
                    std::erase_if(occupied_[best],
                                  [&](const auto& entry) { return entry.second.owner == e; });
                    spill(*e);
                }
            }
            occupy(best, *it);
        }
    }

    void spill(interval& it) {
        assigned_[vindex(it.v)] = mir::no_reg;
        slot_[vindex(it.v)] = f_.add_frame_object(spill_size(it.v), spill_align(it.v));
    }

    std::expected<void, std::string> rewrite() {
        constexpr reg scratch[] = {r10, r11};
        constexpr reg scratch_xmm[] = {xmm(14), xmm(15)};
        std::vector<reg> saved;
        for (reg p : assigned_) {
            if (p != mir::no_reg && callee_saved(p) && std::ranges::find(saved, p) == saved.end()) {
                saved.push_back(p);
            }
        }
        std::ranges::sort(saved);
        f_.set_saved_registers(saved);
        auto slot_memory = [&](reg v) {
            mir::memory m;
            m.frame = slot_[vindex(v)];
            return operand::mem_ref(m, spill_size(v));
        };
        for (mir::block& b : f_.blocks()) {
            std::vector<mir::instr> out;
            out.reserve(b.instrs.size());
            for (mir::instr& i : b.instrs) {
                std::vector<std::pair<reg, reg>> spilled; // virtual -> scratch
                std::vector<reg> loads;
                std::vector<reg> stores;
                auto map = [&](reg& r, bool is_use,
                               bool is_def) -> std::expected<void, std::string> {
                    if (!mir::is_virtual(r)) {
                        return {};
                    }
                    reg v = r;
                    if (reg p = assigned_[vindex(v)]; p != mir::no_reg) {
                        r = p;
                        return {};
                    }
                    if (slot_[vindex(v)] < 0) {
                        // Never live: a definition nobody reads. Any scratch register will do.
                        slot_[vindex(v)] = f_.add_frame_object(spill_size(v), spill_align(v));
                    }
                    reg s = mir::no_reg;
                    for (const auto& [virt, phys] : spilled) {
                        if (virt == v) {
                            s = phys;
                        }
                    }
                    if (s == mir::no_reg) {
                        bool x = f_.vreg_class(v) == xmm_class;
                        usize same = 0;
                        for (const auto& [virt, phys] : spilled) {
                            same += (f_.vreg_class(virt) == xmm_class) == x ? 1 : 0;
                        }
                        if (same == std::size(scratch)) {
                            return std::unexpected(
                                std::string("an instruction uses more than two spilled values"));
                        }
                        s = x ? scratch_xmm[same] : scratch[same];
                        spilled.emplace_back(v, s);
                    }
                    if (is_use && std::ranges::find(loads, v) == loads.end()) {
                        loads.push_back(v);
                    }
                    if (is_def && std::ranges::find(stores, v) == stores.end()) {
                        stores.push_back(v);
                    }
                    r = s;
                    return {};
                };
                for (operand& o : i.ops) {
                    std::expected<void, std::string> r;
                    if (o.kind == operand_kind::reg_ref) {
                        r = map(o.r, o.use, o.def);
                    } else if (o.kind == operand_kind::mem) {
                        r = map(o.mem.base, true, false);
                        if (r) {
                            r = map(o.mem.index, true, false);
                        }
                    }
                    if (!r) {
                        return r;
                    }
                }
                auto scratch_of = [&](reg v) {
                    for (const auto& [virt, phys] : spilled) {
                        if (virt == v) {
                            return phys;
                        }
                    }
                    return mir::no_reg;
                };
                auto move_op = [&](reg v) {
                    return spill_size(v) >= 16             ? op::movups
                           : f_.vreg_class(v) == xmm_class ? op::movq
                                                           : op::mov;
                };
                for (reg v : loads) {
                    out.push_back(make(move_op(v), {operand::def_reg(scratch_of(v), spill_size(v)),
                                                    slot_memory(v)}));
                }
                // A copy between equal registers does nothing (except a 4-byte general-purpose
                // one, which clears the upper half; for xmm registers only the low bits
                // matter).
                bool redundant = is_copy(i) && i.ops[0].r == i.ops[1].r &&
                                 (is_xmm(i.ops[0].r) ||
                                  (i.ops[0].size == i.ops[1].size && i.ops[0].size != 4)) &&
                                 stores.empty() && loads.empty();
                if (!redundant) {
                    out.push_back(std::move(i));
                }
                for (reg v : stores) {
                    out.push_back(
                        make(move_op(v),
                             {slot_memory(v), operand::use_reg(scratch_of(v), spill_size(v))}));
                }
            }
            b.instrs = std::move(out);
        }
        return {};
    }
};

} // namespace

std::expected<void, std::string> allocate_registers_linear(mir::function& f) {
    return linear_scan(f).run();
}

} // namespace alpine::x86
