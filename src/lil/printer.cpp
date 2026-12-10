#include "alpine/lil/printer.hpp"

#include <charconv>
#include <cmath>
#include <unordered_map>
#include <unordered_set>

namespace alpine::lil {

namespace {

bool is_identifier_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' ||
           c == '.' || c == '$';
}

bool all_digits(std::string_view text) {
    if (text.empty()) {
        return false;
    }
    for (char c : text) {
        if (c < '0' || c > '9') {
            return false;
        }
    }
    return true;
}

void print_quoted(std::string& out, std::string_view text) {
    static constexpr char hex[] = "0123456789ABCDEF";
    out += '"';
    for (char c : text) {
        auto byte = static_cast<unsigned char>(c);
        if (byte >= 0x20 && byte < 0x7f && c != '"' && c != '\\') {
            out += c;
        } else {
            out += '\\';
            out += hex[byte >> 4];
            out += hex[byte & 15];
        }
    }
    out += '"';
}

void print_identifier(std::string& out, std::string_view text) {
    if (is_plain_identifier(text)) {
        out += text;
    } else {
        print_quoted(out, text);
    }
}

void print_float(std::string& out, const constant_float* c) {
    float_format format = c->ty()->float_kind();
    double as_double = c->to_double();
    bool decimal =
        (format == float_format::f32 || format == float_format::f64) && !std::isnan(as_double);
    if (!decimal) {
        out += "0x";
        out += c->bits().to_string(16);
        return;
    }
    char buffer[64];
    std::to_chars_result result{};
    if (format == float_format::f32) {
        result = std::to_chars(buffer, buffer + sizeof(buffer), static_cast<float>(as_double));
    } else {
        result = std::to_chars(buffer, buffer + sizeof(buffer), as_double);
    }
    std::string_view text(buffer, static_cast<usize>(result.ptr - buffer));
    out += text;
    if (text.find_first_of(".eni") == std::string_view::npos) {
        out += ".0";
    }
}

/// Assigns printable names to the values and blocks of one function.
class slot_tracker {
public:
    explicit slot_tracker(const function& f) {
        for (const argument* a : f.args()) {
            assign_value(a);
        }
        for (const basic_block& b : f.blocks()) {
            assign_block(&b);
            for (const block_param* p : b.params()) {
                assign_value(p);
            }
            for (const instruction& i : b.instructions()) {
                if (!i.ty()->is_void()) {
                    assign_value(&i);
                }
            }
        }
    }

    [[nodiscard]] const std::string& value_name(const value* v) const {
        static const std::string unknown = "<unknown>";
        auto it = values_.find(v);
        return it == values_.end() ? unknown : it->second;
    }

    [[nodiscard]] const std::string& block_name(const basic_block* b) const {
        static const std::string unknown = "<unknown>";
        auto it = blocks_.find(b);
        return it == blocks_.end() ? unknown : it->second;
    }

private:
    static std::string unique(std::unordered_set<std::string>& used, std::string_view wanted,
                              std::string_view prefix, u32& counter) {
        std::string candidate;
        if (!wanted.empty() && !all_digits(wanted)) {
            candidate = std::string(wanted);
            for (u32 suffix = 1; used.contains(candidate); ++suffix) {
                candidate = std::string(wanted) + "." + std::to_string(suffix);
            }
        } else {
            do {
                candidate = std::string(prefix) + std::to_string(counter++);
            } while (used.contains(candidate));
        }
        used.insert(candidate);
        return candidate;
    }

    void assign_value(const value* v) {
        std::string name;
        print_identifier(name, unique(used_values_, v->name(), "", next_value_));
        values_.emplace(v, std::move(name));
    }

    void assign_block(const basic_block* b) {
        // Labels have no sigil, so a label that starts with a digit must be quoted.
        std::string wanted = unique(used_blocks_, b->name(), "bb", next_block_);
        std::string name;
        if (wanted.front() >= '0' && wanted.front() <= '9') {
            print_quoted(name, wanted);
        } else {
            print_identifier(name, wanted);
        }
        blocks_.emplace(b, std::move(name));
    }

    std::unordered_map<const value*, std::string> values_;
    std::unordered_map<const basic_block*, std::string> blocks_;
    std::unordered_set<std::string> used_values_;
    std::unordered_set<std::string> used_blocks_;
    u32 next_value_ = 0;
    u32 next_block_ = 0;
};

class printer {
public:
    explicit printer(std::string& out) : out_(out) {}

    void print_module(const module& m) {
        out_ += "module ";
        print_quoted(out_, m.name());
        out_ += "\ntarget ";
        print_quoted(out_, m.target().to_string());
        out_ += '\n';
        if (m.cpu() != alpine::cpu{}) {
            out_ += "cpu ";
            print_quoted(out_, m.cpu().to_string());
            out_ += '\n';
        }
        if (!m.globals().empty()) {
            out_ += '\n';
        }
        for (const global_variable* g : m.globals()) {
            print_global(*g);
        }
        for (const function* f : m.functions()) {
            out_ += '\n';
            print_function(*f);
        }
    }

    void print_function(const function& f) {
        slot_tracker slots(f);
        slots_ = &slots;
        if (f.is_declaration()) {
            out_ += "extern ";
        } else if (f.linkage() == linkage::external) {
            out_ += "export ";
        }
        if (f.is_noinline()) {
            out_ += "noinline ";
        }
        out_ += "func @";
        print_identifier(out_, f.name());
        out_ += '(';
        const type* sig = f.signature();
        for (usize i = 0; i < f.args().size(); ++i) {
            if (i != 0) {
                out_ += ", ";
            }
            sig->params()[i]->print(out_);
            if (!f.is_declaration()) {
                out_ += " %";
                out_ += slots.value_name(f.arg(i));
            }
        }
        if (sig->is_variadic()) {
            out_ += f.args().empty() ? "..." : ", ...";
        }
        out_ += ')';
        if (!sig->return_type()->is_void()) {
            out_ += " -> ";
            sig->return_type()->print(out_);
        }
        if (f.is_declaration()) {
            out_ += '\n';
            slots_ = nullptr;
            return;
        }
        out_ += " {\n";
        for (const basic_block& b : f.blocks()) {
            print_block(b);
        }
        out_ += "}\n";
        slots_ = nullptr;
    }

private:
    void print_global(const global_variable& g) {
        if (g.is_declaration()) {
            out_ += "extern ";
        } else if (g.linkage() == linkage::external) {
            out_ += "export ";
        }
        out_ += g.is_const() ? "const @" : "global @";
        print_identifier(out_, g.name());
        out_ += " : ";
        g.value_type()->print(out_);
        const initializer& init = g.init();
        switch (init.which) {
        case initializer::kind::none:
            break;
        case initializer::kind::zero:
            out_ += " = zeroinit";
            break;
        case initializer::kind::constant:
            out_ += " = ";
            print_operand(init.constant);
            break;
        case initializer::kind::bytes:
            out_ += " = c";
            print_quoted(out_, init.bytes);
            if (!init.pointers.empty()) {
                out_ += " with [";
                for (usize i = 0; i < init.pointers.size(); ++i) {
                    const pointer_fixup& p = init.pointers[i];
                    out_ += i == 0 ? "" : ", ";
                    out_ += std::to_string(p.offset) + ": ";
                    print_operand(p.target);
                    if (p.addend != 0) {
                        out_ += " + " + std::to_string(p.addend);
                    }
                }
                out_ += "]";
            }
            break;
        }
        if (g.align() != 0) {
            out_ += ", align ";
            out_ += std::to_string(g.align());
        }
        out_ += '\n';
    }

    void print_block(const basic_block& b) {
        out_ += slots_->block_name(&b);
        if (!b.params().empty()) {
            out_ += '(';
            for (usize i = 0; i < b.params().size(); ++i) {
                if (i != 0) {
                    out_ += ", ";
                }
                b.param(i)->ty()->print(out_);
                out_ += " %";
                out_ += slots_->value_name(b.param(i));
            }
            out_ += ')';
        }
        out_ += ":\n";
        for (const instruction& i : b.instructions()) {
            out_ += "    ";
            print_instruction(i);
            out_ += '\n';
        }
    }

    void print_operand(const value* v) {
        if (v == nullptr) {
            out_ += "<null operand>";
            return;
        }
        switch (v->kind()) {
        case value_kind::constant_int: {
            const auto* c = static_cast<const constant_int*>(v);
            if (c->ty()->is_bool()) {
                out_ += c->get().is_zero() ? "false" : "true";
            } else {
                out_ += c->get().to_string(10, true);
            }
            return;
        }
        case value_kind::constant_float:
            print_float(out_, static_cast<const constant_float*>(v));
            return;
        case value_kind::constant_null:
            out_ += "null";
            return;
        case value_kind::constant_vector: {
            const auto* c = static_cast<const constant_vector*>(v);
            out_ += '<';
            for (usize n = 0; n < c->count(); ++n) {
                out_ += n == 0 ? "" : ", ";
                print_operand(c->element(n));
            }
            out_ += '>';
            return;
        }
        case value_kind::constant_poison:
            out_ += "poison";
            return;
        case value_kind::global_variable:
        case value_kind::function:
            out_ += '@';
            print_identifier(out_, v->name());
            return;
        case value_kind::argument:
        case value_kind::block_param:
        case value_kind::instruction:
            out_ += '%';
            out_ += slots_ != nullptr ? slots_->value_name(v) : std::string("<local>");
            return;
        }
    }

    void print_typed(const value* v) {
        if (v == nullptr) {
            out_ += "<null operand>";
            return;
        }
        v->ty()->print(out_);
        out_ += ' ';
        print_operand(v);
    }

    void print_flags(const instruction& i) {
        for (const flag_name& f : flag_names) {
            if (i.has_flag(f.bit)) {
                out_ += '.';
                out_ += f.text;
            }
        }
    }

    void print_target(const instruction& i, usize index) {
        out_ += slots_->block_name(i.target(index));
        std::span<const use> args = i.target_args(index);
        if (args.empty()) {
            return;
        }
        out_ += '(';
        for (usize a = 0; a < args.size(); ++a) {
            if (a != 0) {
                out_ += ", ";
            }
            print_operand(args[a].get());
        }
        out_ += ')';
    }

    void print_align(const instruction& i) {
        if (i.align() != 0) {
            out_ += ", align ";
            out_ += std::to_string(i.align());
        }
    }

    void print_instruction(const instruction& i) {
        if (!i.ty()->is_void()) {
            out_ += '%';
            out_ += slots_->value_name(&i);
            out_ += " = ";
        }
        out_ += opcode_name(i.op());
        switch (category(i.op())) {
        case opcode_category::int_binary:
        case opcode_category::float_binary:
            print_flags(i);
            out_ += ' ';
            print_typed(i.operand(0));
            out_ += ", ";
            print_operand(i.operand(1));
            return;
        case opcode_category::float_unary:
        case opcode_category::freeze:
            print_flags(i);
            out_ += ' ';
            print_typed(i.operand(0));
            return;
        case opcode_category::int_compare:
            out_ += '.';
            out_ += predicate_name(i.int_pred());
            out_ += ' ';
            print_typed(i.operand(0));
            out_ += ", ";
            print_operand(i.operand(1));
            return;
        case opcode_category::float_compare:
            out_ += '.';
            out_ += predicate_name(i.float_pred());
            print_flags(i);
            out_ += ' ';
            print_typed(i.operand(0));
            out_ += ", ";
            print_operand(i.operand(1));
            return;
        case opcode_category::cast:
            out_ += ' ';
            print_typed(i.operand(0));
            out_ += " to ";
            i.ty()->print(out_);
            return;
        case opcode_category::select:
            out_ += ' ';
            print_typed(i.operand(0));
            out_ += ", ";
            print_typed(i.operand(1));
            out_ += ", ";
            print_operand(i.operand(2));
            return;
        case opcode_category::vector:
            // extractelement <4 x i32> %v, i64 %i
            // insertelement <4 x i32> %v, i32 %x, i64 %i
            // shufflevector <4 x i32> %a, %b, <2 x i32> <0, 5>
            out_ += ' ';
            print_typed(i.operand(0));
            out_ += ", ";
            if (i.op() == opcode::shufflevector) {
                print_operand(i.operand(1));
                out_ += ", ";
                print_typed(i.operand(2));
                return;
            }
            print_typed(i.operand(1));
            if (i.op() == opcode::insertelement) {
                out_ += ", ";
                print_typed(i.operand(2));
            }
            return;
        case opcode_category::memory:
            print_memory(i);
            return;
        case opcode_category::call:
            print_flags(i);
            out_ += ' ';
            i.ty()->print(out_);
            out_ += ' ';
            print_operand(i.callee());
            out_ += '(';
            for (usize a = 0; a < i.call_arg_count(); ++a) {
                if (a != 0) {
                    out_ += ", ";
                }
                print_typed(i.call_arg(a));
            }
            out_ += ')';
            return;
        case opcode_category::terminator:
            print_terminator(i);
            return;
        }
    }

    void print_memory(const instruction& i) {
        print_flags(i);
        out_ += ' ';
        switch (i.op()) {
        case opcode::alloca:
            i.aux_type()->print(out_);
            print_align(i);
            return;
        case opcode::load:
            i.ty()->print(out_);
            out_ += ", ";
            print_operand(i.operand(0));
            print_align(i);
            return;
        case opcode::store:
            print_typed(i.operand(0));
            out_ += ", ";
            print_operand(i.operand(1));
            print_align(i);
            return;
        case opcode::ptradd:
            print_operand(i.operand(0));
            out_ += ", ";
            print_typed(i.operand(1));
            return;
        default:
            ALPINE_UNREACHABLE("not a memory opcode");
        }
    }

    void print_terminator(const instruction& i) {
        switch (i.op()) {
        case opcode::ret:
            if (i.operand_count() == 1) {
                out_ += ' ';
                print_operand(i.operand(0));
            }
            return;
        case opcode::jmp:
            out_ += ' ';
            print_target(i, 0);
            return;
        case opcode::br:
            out_ += ' ';
            print_operand(i.operand(0));
            out_ += ", ";
            print_target(i, 0);
            out_ += ", ";
            print_target(i, 1);
            return;
        case opcode::switch_:
            out_ += ' ';
            print_typed(i.operand(0));
            out_ += ", ";
            print_target(i, 0);
            out_ += " [";
            for (usize c = 0; c < i.case_count(); ++c) {
                if (c != 0) {
                    out_ += ", ";
                }
                print_operand(i.case_value(c));
                out_ += ": ";
                print_target(i, c + 1);
            }
            out_ += ']';
            return;
        default:
            return;
        }
    }

    std::string& out_;
    const slot_tracker* slots_ = nullptr;
};

} // namespace

bool is_plain_identifier(std::string_view text) {
    if (text.empty()) {
        return false;
    }
    for (char c : text) {
        if (!is_identifier_char(c)) {
            return false;
        }
    }
    return true;
}

void print(const module& m, std::string& out) {
    printer(out).print_module(m);
}

std::string print(const module& m) {
    std::string out;
    print(m, out);
    return out;
}

std::string print(const function& f) {
    std::string out;
    printer(out).print_function(f);
    return out;
}

} // namespace alpine::lil
