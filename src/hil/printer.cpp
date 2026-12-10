#include "alpine/hil/printer.hpp"

namespace alpine::hil {

namespace {

constexpr int prec_or = 1;
constexpr int prec_and = 2;
constexpr int prec_compare = 3;
constexpr int prec_add = 4;
constexpr int prec_mul = 5;
constexpr int prec_cast = 6;
constexpr int prec_unary = 7;
constexpr int prec_postfix = 8;
constexpr int prec_primary = 9;

int precedence(const expr* e) {
    switch (e->kind) {
    case expr_kind::binary:
        switch (e->as<binary_expr>().op) {
        case binary_op::logical_or:
            return prec_or;
        case binary_op::logical_and:
            return prec_and;
        case binary_op::eq:
        case binary_op::ne:
        case binary_op::lt:
        case binary_op::le:
        case binary_op::gt:
        case binary_op::ge:
            return prec_compare;
        case binary_op::add:
        case binary_op::sub:
        case binary_op::add_wrap:
        case binary_op::sub_wrap:
        case binary_op::bit_or:
        case binary_op::bit_xor:
            return prec_add;
        default:
            return prec_mul;
        }
    case expr_kind::cast:
        return prec_cast;
    case expr_kind::unary:
        return prec_unary;
    case expr_kind::call:
    case expr_kind::index:
    case expr_kind::slice:
    case expr_kind::field:
    case expr_kind::deref:
        return prec_postfix;
    default:
        return prec_primary;
    }
}

void escape(std::string& out, std::string_view bytes, char quote) {
    static constexpr char hex[] = "0123456789abcdef";
    for (char c : bytes) {
        switch (c) {
        case '\n':
            out += "\\n";
            break;
        case '\t':
            out += "\\t";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\0':
            out += "\\0";
            break;
        case '\\':
            out += "\\\\";
            break;
        default:
            if (c == quote) {
                out += '\\';
                out += c;
            } else if (static_cast<unsigned char>(c) < 0x20 ||
                       static_cast<unsigned char>(c) >= 0x7f) {
                auto u = static_cast<unsigned char>(c);
                out += "\\x";
                out += hex[u >> 4];
                out += hex[u & 15];
            } else {
                out += c;
            }
        }
    }
}

class printer {
public:
    std::string run(const module& m) {
        bool first = true;
        for (const decl* d : m.decls) {
            if (!first) {
                out_ += "\n";
            }
            first = false;
            print_decl(d);
        }
        return std::move(out_);
    }

private:
    void indent() { out_.append(static_cast<usize>(depth_) * 4, ' '); }

    void print_type(const type_expr* t) {
        switch (t->kind) {
        case type_expr_kind::named:
            out_ += t->name;
            return;
        case type_expr_kind::pointer:
            out_ += t->nullable ? "?^" : "^";
            if (t->is_const) {
                out_ += "const ";
            }
            print_type(t->element);
            return;
        case type_expr_kind::array:
            out_ += "[" + std::to_string(t->count) + "]";
            print_type(t->element);
            return;
        case type_expr_kind::slice:
            out_ += t->is_const ? "[]const " : "[]";
            print_type(t->element);
            return;
        case type_expr_kind::vector:
            out_ += "<" + std::to_string(t->count) + ">";
            print_type(t->element);
            return;
        case type_expr_kind::function:
            out_ += "fun(";
            for (usize i = 0; i < t->params.size(); ++i) {
                out_ += i == 0 ? "" : ", ";
                print_type(t->params[i]);
            }
            if (t->variadic) {
                out_ += t->params.empty() ? "..." : ", ...";
            }
            out_ += ")";
            if (t->element != nullptr) {
                out_ += " -> ";
                print_type(t->element);
            }
            return;
        }
    }

    void print_decl(const decl* d) {
        switch (d->kind) {
        case decl_kind::structure: {
            const auto* s = static_cast<const struct_decl*>(d);
            out_ += s->is_union ? "union " : s->is_packed ? "packed struct " : "struct ";
            out_ += std::string(s->name) + " {\n";
            for (const field_decl& f : s->fields) {
                out_ += "    ";
                print_type(f.type_syntax);
                out_ += " " + std::string(f.name) + ";\n";
            }
            out_ += "}\n";
            return;
        }
        case decl_kind::enumeration: {
            const auto* e = static_cast<const enum_decl*>(d);
            out_ += "enum " + std::string(e->name);
            if (e->backing_syntax != nullptr) {
                out_ += " : ";
                print_type(e->backing_syntax);
            }
            out_ += " {\n";
            for (const enum_member& m : e->members) {
                out_ += "    " + std::string(m.name);
                if (m.value != nullptr) {
                    out_ += " = ";
                    print_expr(m.value, prec_or);
                }
                out_ += ",\n";
            }
            out_ += "}\n";
            return;
        }
        case decl_kind::variable: {
            const auto* v = static_cast<const variable_decl*>(d);
            out_ += v->is_export ? "export " : v->is_extern ? "extern " : "";
            print_variable(v);
            out_ += ";\n";
            return;
        }
        case decl_kind::function: {
            const auto* f = static_cast<const function_decl*>(d);
            out_ += f->is_export ? "export " : f->is_extern ? "extern " : "";
            print_type(f->return_syntax);
            out_ += " " + std::string(f->name) + "(";
            for (usize i = 0; i < f->params.size(); ++i) {
                out_ += i == 0 ? "" : ", ";
                print_type(f->params[i]->type_syntax);
                if (!f->params[i]->name.empty()) {
                    out_ += " " + std::string(f->params[i]->name);
                }
            }
            if (f->is_variadic) {
                out_ += f->params.empty() ? "..." : ", ...";
            }
            out_ += ")";
            if (f->body == nullptr) {
                out_ += ";\n";
            } else {
                out_ += " ";
                print_block(f->body);
                out_ += "\n";
            }
            return;
        }
        }
    }

    void print_variable(const variable_decl* v) {
        if (v->is_const) {
            out_ += "const ";
        }
        print_type(v->type_syntax);
        out_ += " " + std::string(v->name);
        if (v->init != nullptr) {
            out_ += " = ";
            print_expr(v->init, prec_or);
        }
    }

    void print_block(const block_stmt* b) {
        out_ += "{\n";
        ++depth_;
        for (const stmt* s : b->stmts) {
            indent();
            print_stmt(s);
            out_ += "\n";
        }
        --depth_;
        indent();
        out_ += "}";
    }

    /// A statement used as a body: always printed as a block.
    void print_body(const stmt* s) {
        if (s->kind == stmt_kind::block) {
            print_block(&s->as<block_stmt>());
            return;
        }
        out_ += "{\n";
        ++depth_;
        indent();
        print_stmt(s);
        out_ += "\n";
        --depth_;
        indent();
        out_ += "}";
    }

    /// Declarations, assignments and expressions, without the ';'.
    void print_simple(const stmt* s) {
        switch (s->kind) {
        case stmt_kind::declaration:
            print_variable(s->as<declaration_stmt>().variable);
            return;
        case stmt_kind::expression:
            print_expr(s->as<expression_stmt>().value, prec_or);
            return;
        case stmt_kind::assign: {
            const auto& a = s->as<assign_stmt>();
            print_expr(a.target, prec_or);
            out_ += " ";
            if (a.compound) {
                out_ += spelling(a.op);
            }
            out_ += "= ";
            print_expr(a.value, prec_or);
            return;
        }
        default:
            ALPINE_UNREACHABLE("not a simple statement");
        }
    }

    void print_stmt(const stmt* s) {
        switch (s->kind) {
        case stmt_kind::block:
            print_block(&s->as<block_stmt>());
            return;
        case stmt_kind::declaration:
        case stmt_kind::expression:
        case stmt_kind::assign:
            print_simple(s);
            out_ += ";";
            return;
        case stmt_kind::if_: {
            const auto& i = s->as<if_stmt>();
            out_ += "if (";
            print_expr(i.condition, prec_or);
            out_ += ") ";
            print_body(i.then_branch);
            if (i.else_branch != nullptr) {
                out_ += " else ";
                if (i.else_branch->kind == stmt_kind::if_) {
                    print_stmt(i.else_branch);
                } else {
                    print_body(i.else_branch);
                }
            }
            return;
        }
        case stmt_kind::while_: {
            const auto& w = s->as<while_stmt>();
            out_ += "while (";
            print_expr(w.condition, prec_or);
            out_ += ") ";
            print_body(w.body);
            return;
        }
        case stmt_kind::for_: {
            const auto& f = s->as<for_stmt>();
            out_ += "for (";
            if (f.init != nullptr) {
                print_simple(f.init);
            }
            out_ += ";";
            if (f.condition != nullptr) {
                out_ += " ";
                print_expr(f.condition, prec_or);
            }
            out_ += ";";
            if (f.step != nullptr) {
                out_ += " ";
                print_simple(f.step);
            }
            out_ += ") ";
            print_body(f.body);
            return;
        }
        case stmt_kind::break_:
            out_ += "break;";
            return;
        case stmt_kind::continue_:
            out_ += "continue;";
            return;
        case stmt_kind::return_: {
            const auto& r = s->as<return_stmt>();
            out_ += "return";
            if (r.value != nullptr) {
                out_ += " ";
                print_expr(r.value, prec_or);
            }
            out_ += ";";
            return;
        }
        }
    }

    void print_expr(const expr* e, int min_precedence) {
        bool parens = precedence(e) < min_precedence;
        if (parens) {
            out_ += "(";
        }
        print_expr_inner(e);
        if (parens) {
            out_ += ")";
        }
    }

    void print_expr_inner(const expr* e) {
        switch (e->kind) {
        case expr_kind::int_literal: {
            const auto& lit = e->as<int_literal_expr>();
            if (lit.is_char) {
                out_ += "'";
                escape(out_, std::string(1, static_cast<char>(lit.value.low_u64())), '\'');
                out_ += "'";
            } else {
                out_ += lit.value.to_string(10);
            }
            return;
        }
        case expr_kind::float_literal:
            out_ += e->as<float_literal_expr>().text;
            return;
        case expr_kind::bool_literal:
            out_ += e->as<bool_literal_expr>().value ? "true" : "false";
            return;
        case expr_kind::null_literal:
            out_ += "null";
            return;
        case expr_kind::string_literal:
            out_ += "\"";
            escape(out_, e->as<string_literal_expr>().value, '"');
            out_ += "\"";
            return;
        case expr_kind::name:
            out_ += e->as<name_expr>().name;
            return;
        case expr_kind::unary: {
            const auto& u = e->as<unary_expr>();
            out_ += spelling(u.op);
            // Keep "- -x" and "& &x" from reading as other tokens.
            if (u.operand->kind == expr_kind::unary &&
                (u.op == unary_op::neg || u.op == unary_op::address_of)) {
                out_ += " ";
            }
            print_expr(u.operand, prec_unary);
            return;
        }
        case expr_kind::binary: {
            const auto& b = e->as<binary_expr>();
            int p = precedence(e);
            print_expr(b.lhs, is_comparison(b.op) ? p + 1 : p);
            out_ += " " + std::string(spelling(b.op)) + " ";
            print_expr(b.rhs, p + 1);
            return;
        }
        case expr_kind::call: {
            const auto& c = e->as<call_expr>();
            print_expr(c.callee, prec_postfix);
            out_ += "(";
            for (usize i = 0; i < c.args.size(); ++i) {
                out_ += i == 0 ? "" : ", ";
                print_expr(c.args[i], prec_or);
            }
            out_ += ")";
            return;
        }
        case expr_kind::index: {
            const auto& ix = e->as<index_expr>();
            print_expr(ix.base, prec_postfix);
            out_ += "[";
            print_expr(ix.index, prec_or);
            out_ += "]";
            return;
        }
        case expr_kind::slice: {
            const auto& sl = e->as<slice_expr>();
            print_expr(sl.base, prec_postfix);
            out_ += "[";
            if (sl.low != nullptr) {
                print_expr(sl.low, prec_or);
            }
            out_ += "..";
            if (sl.high != nullptr) {
                print_expr(sl.high, prec_or);
            }
            out_ += "]";
            return;
        }
        case expr_kind::field: {
            const auto& f = e->as<field_expr>();
            print_expr(f.base, prec_postfix);
            out_ += "." + std::string(f.name);
            return;
        }
        case expr_kind::deref:
            print_expr(e->as<deref_expr>().pointer, prec_postfix);
            out_ += "^";
            return;
        case expr_kind::cast: {
            const auto& c = e->as<cast_expr>();
            print_expr(c.operand, prec_cast);
            out_ += " as ";
            print_type(c.target);
            return;
        }
        case expr_kind::aggregate: {
            const auto& a = e->as<aggregate_expr>();
            print_type(a.type_syntax);
            out_ += "{";
            for (usize i = 0; i < a.elements.size(); ++i) {
                out_ += i == 0 ? "" : ", ";
                if (!a.elements[i].field.empty()) {
                    out_ += std::string(a.elements[i].field) + ": ";
                }
                print_expr(a.elements[i].value, prec_or);
            }
            out_ += "}";
            return;
        }
        case expr_kind::intrinsic: {
            const auto& i = e->as<intrinsic_expr>();
            out_ += "@" + std::string(intrinsic_name(i.which)) + "(";
            bool first = true;
            if (i.type_arg != nullptr) {
                print_type(i.type_arg);
                first = false;
            }
            for (const expr* a : i.args) {
                out_ += first ? "" : ", ";
                first = false;
                print_expr(a, prec_or);
            }
            out_ += ")";
            return;
        }
        }
    }

    std::string out_;
    int depth_ = 0;
};

} // namespace

std::string print(const module& m) {
    return printer().run(m);
}

} // namespace alpine::hil
