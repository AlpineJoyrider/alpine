// The machine scheduler (O2 and up, not for size): a list scheduler over allocated machine
// code, one region of a block at a time.
//
// Within a region, an instruction depends on an earlier one when it reads a register the other
// writes, writes one the other reads or writes (registers are physical by now, so reuse makes
// false dependences that must be kept), touches the flags in an order that matters, or when
// both access memory and one of them may write it. Calls, pushes, pops, system calls,
// vzeroupper and branches end a region and stay where they are.
//
// Each instruction gets a latency from a simple model of current x86 cores (loads 4 cycles,
// multiplies 3 (pmulld 10), lane moves across 128-bit halves 3, divisions 20 or more,
// floating-point arithmetic 4). The scheduler issues one instruction per cycle: of those whose
// inputs are ready, the one with the longest path of latencies to the end of the region, then
// the earliest in the original order. That starts loads and long chains early, so their
// results are ready when needed, and lets independent work fill the waits. Out-of-order cores
// do much of this themselves, but only within their window, and a good order also helps the
// front end.

#include "alpine/x86/codegen.hpp"
#include "alpine/x86/x86.hpp"

#include <algorithm>
#include <vector>

namespace alpine::x86 {

namespace {

using mir::operand;
using mir::operand_kind;
using mir::reg;

/// Longer regions are left as they are: building the dependences is quadratic.
constexpr usize max_region = 512;

bool barrier(op o) {
    switch (o) {
    case op::call:
    case op::ret:
    case op::jmp:
    case op::jcc:
    case op::push:
    case op::pop:
    case op::syscall:
    case op::ud2:
    case op::cpuid:
    case op::xgetbv:
    case op::vzeroupper: // clears every ymm register's high half
        return true;
    default:
        return false;
    }
}

bool reads_flags(op o) {
    return o == op::adc || o == op::sbb || o == op::setcc || o == op::cmovcc || o == op::jcc;
}

/// Whether the instruction leaves the flags alone (conservatively: shifts may set them).
bool keeps_flags(op o) {
    switch (o) {
    case op::mov:
    case op::movzx:
    case op::movsx:
    case op::lea:
    case op::movq:
    case op::movups:
    case op::nop:
    case op::not_:
    case op::cqo:
    case op::setcc:
    case op::cmovcc:
    case op::addf:
    case op::subf:
    case op::mulf:
    case op::divf:
    case op::cvtsi2f:
    case op::cvttf2si:
    case op::cvtf2f:
        return true;
    default:
        return false;
    }
}

u32 latency(const mir::instr& i, bool loads) {
    u32 base = 1;
    switch (static_cast<op>(i.op)) {
    case op::imul:
    case op::mul:
    case op::pmullw:
    case op::pmuludq:
    case op::vpbroadcastb:
    case op::vpbroadcastw:
    case op::vpbroadcastd:
    case op::vpbroadcastq:
    case op::vextracti128:
    case op::vinserti128:
        base = 3;
        break;
    case op::pmulld:
        base = 10;
        break;
    case op::div:
    case op::idiv:
        base = 25;
        break;
    case op::addf:
    case op::subf:
    case op::mulf:
    case op::addps:
    case op::addpd:
    case op::subps:
    case op::subpd:
    case op::mulps:
    case op::mulpd:
    case op::cvtsi2f:
    case op::cvttf2si:
    case op::cvtf2f:
    case op::cvtdq2ps:
    case op::cvttps2dq:
        base = 4;
        break;
    case op::divf:
    case op::divps:
    case op::divpd:
        base = 14;
        break;
    default:
        break;
    }
    return base + (loads ? 4 : 0);
}

/// What one instruction reads and writes.
struct effects {
    std::vector<reg> reads;  ///< Registers, not the flags.
    std::vector<reg> writes; ///< Registers, not the flags.
    bool reads_flags = false;
    bool writes_flags = false;
    bool loads = false;
    bool stores = false;
    i32 frame = -1; ///< The frame object of its memory operand, or -1 for any memory.
};

effects effects_of(const mir::instr& i) {
    effects e;
    auto o = static_cast<op>(i.op);
    for (usize n = 0; n < i.ops.size(); ++n) {
        const operand& x = i.ops[n];
        if (x.kind == operand_kind::reg_ref) {
            if (x.use) {
                e.reads.push_back(x.r);
            }
            if (x.def) {
                e.writes.push_back(x.r);
            }
        } else if (x.kind == operand_kind::mem) {
            for (reg r : {x.mem.base, x.mem.index}) {
                if (r != mir::no_reg) {
                    e.reads.push_back(r);
                }
            }
            if (o == op::lea) {
                continue;
            }
            e.frame = x.mem.frame;
            bool plain_move = o == op::mov || o == op::movq || o == op::movups || o == op::movzx ||
                              o == op::movsx;
            if (n == 0 && plain_move) {
                e.stores = true;
            } else if (n == 0 && o != op::cmp && o != op::test && o != op::ucomif) {
                e.loads = true;
                e.stores = true;
            } else {
                e.loads = true;
            }
        }
    }
    e.reads.insert(e.reads.end(), i.implicit_uses.begin(), i.implicit_uses.end());
    e.writes.insert(e.writes.end(), i.implicit_defs.begin(), i.implicit_defs.end());
    e.reads_flags = reads_flags(o);
    e.writes_flags = !keeps_flags(o);
    return e;
}

bool overlaps(const std::vector<reg>& a, const std::vector<reg>& b) {
    return std::ranges::any_of(a, [&](reg r) { return std::ranges::find(b, r) != b.end(); });
}

/// Whether b must stay after a.
bool depends(const effects& a, const effects& b) {
    if (overlaps(a.writes, b.reads) || overlaps(a.reads, b.writes) ||
        overlaps(a.writes, b.writes)) {
        return true;
    }
    if ((a.stores && (b.loads || b.stores)) || (b.stores && a.loads)) {
        // Different frame objects never overlap.
        return !(a.frame >= 0 && b.frame >= 0 && a.frame != b.frame);
    }
    return false;
}

/// Adds the edges the flags need. Almost every arithmetic instruction sets them, but few
/// results are read: a write whose flags are read (by a later instruction before the next
/// write, or by the branch after the region) keeps its readers after it, and every other write
/// stays out of the stretch from it to its last reader, on the side it was on.
void flag_edges(const std::vector<effects>& fx, bool live_out,
                std::vector<std::vector<usize>>& succs) {
    usize n = fx.size();
    std::vector<usize> writers;
    std::vector<usize> last(n, n);    // for each live writer, its last reader (or itself)
    std::vector<usize> early_readers; // read flags set before the region
    usize current = n;
    for (usize k = 0; k < n; ++k) {
        if (fx[k].reads_flags) {
            if (current == n) {
                early_readers.push_back(k);
            } else {
                succs[current].push_back(k);
                last[current] = k;
            }
        }
        if (fx[k].writes_flags) {
            current = k;
            writers.push_back(k);
        }
    }
    if (live_out && current != n && last[current] == n) {
        last[current] = current;
    }
    for (usize r : early_readers) {
        for (usize w : writers) {
            succs[r].push_back(w);
        }
    }
    for (usize g : writers) {
        if (last[g] == n) {
            continue; // nothing reads these flags
        }
        for (usize w : writers) {
            if (w < g) {
                succs[w].push_back(g);
            } else if (w > last[g]) {
                succs[last[g]].push_back(w);
            }
        }
    }
}

/// Schedules code[begin, end), a region without barriers; live_out says whether the
/// instruction after it reads the flags.
void schedule_region(std::vector<mir::instr>& code, usize begin, usize end, bool live_out) {
    usize n = end - begin;
    if (n < 3 || n > max_region) {
        return;
    }
    std::vector<effects> fx;
    fx.reserve(n);
    for (usize k = begin; k < end; ++k) {
        fx.push_back(effects_of(code[k]));
    }
    std::vector<std::vector<usize>> succs(n);
    for (usize b = 0; b < n; ++b) {
        for (usize a = 0; a < b; ++a) {
            if (depends(fx[a], fx[b])) {
                succs[a].push_back(b);
            }
        }
    }
    flag_edges(fx, live_out, succs);
    std::vector<usize> preds(n, 0);
    for (std::vector<usize>& s : succs) {
        std::ranges::sort(s);
        auto [first, last] = std::ranges::unique(s);
        s.erase(first, last);
        for (usize x : s) {
            ++preds[x];
        }
    }
    std::vector<u32> lat(n);
    std::vector<u32> height(n);
    for (usize k = n; k-- > 0;) {
        lat[k] = latency(code[begin + k], fx[k].loads);
        u32 h = 0;
        for (usize s : succs[k]) {
            h = std::max(h, height[s]);
        }
        height[k] = h + lat[k];
    }
    std::vector<u32> earliest(n, 0);
    std::vector<usize> order;
    order.reserve(n);
    std::vector<bool> done(n, false);
    u32 cycle = 0;
    while (order.size() < n) {
        usize best = n;
        u32 next_cycle = ~u32{0};
        for (usize k = 0; k < n; ++k) {
            if (done[k] || preds[k] != 0) {
                continue;
            }
            if (earliest[k] > cycle) {
                next_cycle = std::min(next_cycle, earliest[k]);
                continue;
            }
            if (best == n || height[k] > height[best]) {
                best = k;
            }
        }
        if (best == n) {
            cycle = next_cycle; // nothing ready: wait for the first result
            continue;
        }
        done[best] = true;
        order.push_back(best);
        for (usize s : succs[best]) {
            --preds[s];
            earliest[s] = std::max(earliest[s], cycle + lat[best]);
        }
        ++cycle;
    }
    std::vector<mir::instr> scheduled;
    scheduled.reserve(n);
    for (usize k : order) {
        scheduled.push_back(std::move(code[begin + k]));
    }
    std::ranges::move(scheduled, code.begin() + static_cast<std::ptrdiff_t>(begin));
}

} // namespace

void schedule_machine_code(mir::function& f) {
    for (mir::block& b : f.blocks()) {
        std::vector<mir::instr>& code = b.instrs;
        usize start = 0;
        for (usize k = 0; k <= code.size(); ++k) {
            if (k == code.size() || barrier(static_cast<op>(code[k].op))) {
                bool live_out = k < code.size() && reads_flags(static_cast<op>(code[k].op));
                schedule_region(code, start, k, live_out);
                start = k + 1;
            }
        }
    }
}

} // namespace alpine::x86
