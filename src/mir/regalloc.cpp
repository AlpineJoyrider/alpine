// The register allocators, shared by the backends through mir::register_target.
//
// The O0 allocator gives every virtual register a stack slot and moves it through scratch
// registers around each instruction.
//
// The O1 allocator is linear scan over live intervals (Poletto and Sarkar). Each virtual
// register gets one interval, the ranges where it is live, computed from block-level liveness.
// Physical registers that instructions name (argument and return registers, and everything a
// call clobbers) form fixed ranges that an interval must not overlap. Intervals that find no
// register are spilled to a stack slot for their whole life and go through the scratch
// registers, as in the O0 allocator. Callee-saved registers that get used are saved by frame
// lowering.

#include "alpine/mir/regalloc.hpp"

#include <algorithm>
#include <map>
#include <vector>

namespace alpine::mir {

namespace {

std::unexpected<std::string> fail(std::string message) {
    return std::unexpected(std::move(message));
}

/// Bytes of a virtual register's stack slot: whole vectors take 16 or 32, everything else 8.
u8 spill_size(const function& f, reg v) {
    return f.vreg_size(v) >= 16 ? f.vreg_size(v) : 8;
}
u8 spill_align(const function& f, reg v) {
    return std::min<u8>(spill_size(f, v), 16);
}

/// Rewrites the virtual registers of i that in_slot accepts to scratch registers, and puts
/// the loads before it and the stores after it into out. slot_of gives each one's stack slot.
template <class InSlot, class SlotOf>
std::expected<void, std::string> through_scratch(function& f, const register_target& t, instr i,
                                                 InSlot&& in_slot, SlotOf&& slot_of,
                                                 std::vector<instr>& out, const char* too_many,
                                                 bool* redundant_copy = nullptr) {
    std::vector<std::pair<reg, reg>> assigned; // virtual -> scratch
    std::vector<reg> loads;
    std::vector<reg> stores;
    // Scratch registers handed out so far, per class: to all registers, or, when definitions
    // may share, separately to registers that are read and to those only written.
    std::map<u8, usize> used_count;
    std::map<u8, usize> def_count;
    bool share = t.defs_share_scratch();
    auto assign = [&](reg v, bool read) -> std::expected<reg, std::string> {
        for (const auto& [virt, phys] : assigned) {
            if (virt == v) {
                return phys;
            }
        }
        u8 c = f.vreg_class(v);
        std::span<const reg> pool = t.scratch(c);
        usize& n = share && !read ? def_count[c] : used_count[c];
        if (n == pool.size()) {
            return fail(too_many);
        }
        reg phys = pool[n++];
        assigned.emplace_back(v, phys);
        return phys;
    };
    auto visit = [&](bool reads) -> std::expected<void, std::string> {
        for (operand& o : i.ops) {
            if (o.kind == operand_kind::reg_ref && mir::is_virtual(o.r) && in_slot(o.r)) {
                // With sharing, registers that are read get theirs first, then the rest.
                bool read = o.use;
                if (share && read != reads) {
                    continue;
                }
                reg v = o.r;
                auto phys = assign(v, read);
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
            } else if (o.kind == operand_kind::mem && (!share || reads)) {
                for (reg* r : {&o.mem.base, &o.mem.index}) {
                    if (mir::is_virtual(*r) && in_slot(*r)) {
                        reg v = *r;
                        auto phys = assign(v, true);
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
        return {};
    };
    if (auto r = visit(true); !r) {
        return r;
    }
    if (share) {
        if (auto r = visit(false); !r) {
            return r;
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
    auto slot_memory = [&](reg v) {
        memory m;
        m.frame = slot_of(v);
        return operand::mem_ref(m, spill_size(f, v));
    };
    for (reg v : loads) {
        out.push_back(t.load(scratch_of(v), slot_memory(v), spill_size(f, v), f.vreg_class(v)));
    }
    bool drop = redundant_copy != nullptr && *redundant_copy && stores.empty() && loads.empty();
    if (!drop) {
        out.push_back(std::move(i));
    }
    for (reg v : stores) {
        out.push_back(t.store(scratch_of(v), slot_memory(v), spill_size(f, v), f.vreg_class(v)));
    }
    return {};
}

/// Calls each register an instruction reads (use) or writes (def), explicit or implicit.
template <class Use, class Def>
void visit_regs(const instr& i, Use&& on_use, Def&& on_def) {
    for (const operand& o : i.ops) {
        if (o.kind == operand_kind::reg_ref) {
            if (o.use) {
                on_use(o.r);
            }
        } else if (o.kind == operand_kind::mem) {
            if (o.mem.base != no_reg) {
                on_use(o.mem.base);
            }
            if (o.mem.index != no_reg) {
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
    reg v = no_reg;
    std::vector<range> ranges; ///< Sorted and disjoint.
    double weight = 0;         ///< Spill cost: uses and definitions, more inside loops.
    reg hint = no_reg;

    [[nodiscard]] u32 start() const { return ranges.front().start; }
};

class linear_scan {
public:
    linear_scan(function& f, const register_target& t) : f_(f), t_(t) {}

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

    function& f_;
    const register_target& t_;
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

    [[nodiscard]] static usize vindex(reg v) { return v - first_virtual; }

    // Positions: instruction n reads at 2n and writes at 2n + 1.
    void number() {
        u32 n = 0;
        auto& blocks = f_.blocks();
        for (usize b = 0; b < blocks.size(); ++b) {
            first_.push_back(n);
            count_.push_back(static_cast<u32>(blocks[b].instrs.size()));
            n += static_cast<u32>(blocks[b].instrs.size());
            std::vector<u32> s;
            for (const instr& i : blocks[b].instrs) {
                for (const operand& o : i.ops) {
                    if (o.kind == operand_kind::block) {
                        s.push_back(static_cast<u32>(o.imm));
                    }
                }
            }
            if ((blocks[b].instrs.empty() || !t_.ends_block(blocks[b].instrs.back())) &&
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
            for (const instr& i : f_.blocks()[b].instrs) {
                visit_regs(
                    i,
                    [&](reg r) {
                        if (is_virtual(r) && !kill[b].test(vindex(r))) {
                            gen[b].set(vindex(r));
                        }
                    },
                    [&](reg r) {
                        if (is_virtual(r)) {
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

    [[nodiscard]] bool fixed(reg r) const { return is_physical(r) && !t_.reserved(r); }

    void build_intervals() {
        usize nv = f_.vreg_count();
        intervals_.assign(nv, {});
        for (usize v = 0; v < nv; ++v) {
            intervals_[v].v = first_virtual + static_cast<reg>(v);
        }
        auto& blocks = f_.blocks();
        for (usize b = 0; b < blocks.size(); ++b) {
            // Virtual registers: walk the block backwards. live_end[v] is where v's current
            // range ends, or ~0 when v is not live.
            std::map<reg, u32> live_end;
            for (usize v = 0; v < nv; ++v) {
                if (live_out_[b].test(v)) {
                    live_end[first_virtual + static_cast<reg>(v)] = block_end(b);
                }
            }
            double weight = in_loop_[b] ? 10.0 : 1.0;
            for (u32 k = count_[b]; k-- > 0;) {
                const instr& i = blocks[b].instrs[k];
                u32 n = first_[b] + k;
                std::vector<reg> uses;
                std::vector<reg> defs;
                visit_regs(
                    i,
                    [&](reg r) {
                        if (is_virtual(r)) {
                            uses.push_back(r);
                        }
                    },
                    [&](reg r) {
                        if (is_virtual(r)) {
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
                const instr& i = blocks[b].instrs[k];
                u32 n = first_[b] + k;
                visit_regs(
                    i,
                    [&](reg r) {
                        if (fixed(r)) {
                            auto it = open.find(r);
                            if (it == open.end()) {
                                open.emplace(r, range{block_start(b), 2 * n}); // live in
                            } else {
                                it->second.end = 2 * n;
                            }
                        }
                    },
                    [&](reg r) {
                        if (fixed(r)) {
                            if (auto it = open.find(r); it != open.end()) {
                                close(r, it->second);
                            }
                            open[r] = range{2 * n + 1, 2 * n + 1};
                        }
                    });
                // Hints: a copy prefers the register on its other side.
                if (t_.is_copy(f_, i)) {
                    reg dst = i.ops[0].r;
                    reg src = i.ops[1].r;
                    if (is_virtual(dst) && intervals_[vindex(dst)].hint == no_reg) {
                        intervals_[vindex(dst)].hint = src;
                    }
                    if (is_virtual(src) && is_physical(dst) &&
                        intervals_[vindex(src)].hint == no_reg) {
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

    void allocate() {
        usize nv = f_.vreg_count();
        assigned_.assign(nv, no_reg);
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
            if (is_virtual(hint)) {
                hint = assigned_[vindex(hint)];
            }
            std::span<const reg> pool = t_.allocatable(f_.vreg_class(it->v));
            std::vector<reg> candidates;
            if (std::ranges::find(pool, hint) != pool.end()) {
                candidates.push_back(hint);
            }
            candidates.insert(candidates.end(), pool.begin(), pool.end());
            // A free register, or else the cheapest set of virtual registers to evict.
            reg best = no_reg;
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
            if (best == no_reg) {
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
        assigned_[vindex(it.v)] = no_reg;
        slot_[vindex(it.v)] = f_.add_frame_object(spill_size(f_, it.v), spill_align(f_, it.v));
    }

    std::expected<void, std::string> rewrite() {
        std::vector<reg> saved;
        for (reg p : assigned_) {
            if (p != no_reg && t_.callee_saved(p) && std::ranges::find(saved, p) == saved.end()) {
                saved.push_back(p);
            }
        }
        std::ranges::sort(saved);
        f_.set_saved_registers(saved);
        auto in_slot = [&](reg v) {
            return assigned_[vindex(v)] == no_reg;
        };
        auto slot_of = [&](reg v) {
            if (slot_[vindex(v)] < 0) {
                // Never live: a definition nobody reads. Any scratch register will do.
                slot_[vindex(v)] = f_.add_frame_object(spill_size(f_, v), spill_align(f_, v));
            }
            return slot_[vindex(v)];
        };
        for (block& b : f_.blocks()) {
            std::vector<instr> out;
            out.reserve(b.instrs.size());
            for (instr& i : b.instrs) {
                // Registers allocated to registers first; the rest go through scratch registers.
                for (operand& o : i.ops) {
                    if (o.kind == operand_kind::reg_ref && is_virtual(o.r) && !in_slot(o.r)) {
                        o.r = assigned_[vindex(o.r)];
                    } else if (o.kind == operand_kind::mem) {
                        for (reg* r : {&o.mem.base, &o.mem.index}) {
                            if (is_virtual(*r) && !in_slot(*r)) {
                                *r = assigned_[vindex(*r)];
                            }
                        }
                    }
                }
                // A copy between equal registers does nothing, as the target decides.
                bool redundant = t_.is_copy(f_, i) && is_physical(i.ops[0].r) &&
                                 i.ops[0].r == i.ops[1].r && t_.removable_copy(i);
                if (auto r = through_scratch(f_, t_, std::move(i), in_slot, slot_of, out,
                                             "an instruction uses more than two spilled values",
                                             &redundant);
                    !r) {
                    return r;
                }
            }
            b.instrs = std::move(out);
        }
        return {};
    }
};

} // namespace

std::expected<void, std::string> allocate_registers_fast(function& f, const register_target& t) {
    std::vector<i32> slots(f.vreg_count(), -1);
    auto slot_of = [&](reg v) {
        i32& s = slots[v - first_virtual];
        if (s < 0) {
            s = f.add_frame_object(spill_size(f, v), spill_align(f, v));
        }
        return s;
    };
    auto every = [](reg) { return true; };
    for (block& b : f.blocks()) {
        std::vector<instr> rewritten;
        rewritten.reserve(b.instrs.size() * 2);
        for (instr& i : b.instrs) {
            if (auto r = through_scratch(f, t, std::move(i), every, slot_of, rewritten,
                                         "an instruction uses more than two virtual registers");
                !r) {
                return r;
            }
        }
        b.instrs = std::move(rewritten);
    }
    return {};
}

std::expected<void, std::string> allocate_registers_linear(function& f, const register_target& t) {
    return linear_scan(f, t).run();
}

} // namespace alpine::mir
