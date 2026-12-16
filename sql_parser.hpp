#pragma once

#include <cctype>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <memory>
#include <optional>
#include <ostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "query_engine.hpp"

// ============================================================================
// 1. Lexer
// ============================================================================
enum class TokenType {
    Ident,
    Number,
    String,
    Op,
    Comma,
    Dot,
    Star,
    LParen,
    RParen,
    Semicolon,
    Eof
};

struct Token {
    TokenType type;
    std::string text;
};

inline std::string to_upper(std::string s) {
    for (char& ch : s) {
        ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    }
    return s;
}

inline std::vector<Token> tokenize(const std::string& sql) {
    std::vector<Token> tokens;
    std::size_t i = 0;

    while (i < sql.size()) {
        const char c = sql[i];
        if (std::isspace(static_cast<unsigned char>(c))) {
            ++i;
            continue;
        }

        if (c == ',') { tokens.push_back({TokenType::Comma, ","}); ++i; continue; }
        if (c == '.') { tokens.push_back({TokenType::Dot, "."}); ++i; continue; }
        if (c == '*') { tokens.push_back({TokenType::Star, "*"}); ++i; continue; }
        if (c == '(') { tokens.push_back({TokenType::LParen, "("}); ++i; continue; }
        if (c == ')') { tokens.push_back({TokenType::RParen, ")"}); ++i; continue; }
        if (c == ';') { tokens.push_back({TokenType::Semicolon, ";"}); ++i; continue; }

        // 2-char and 1-char comparison operators: !=, <=, >=, =, <, >
        if (i + 1 < sql.size()) {
            const std::string two = sql.substr(i, 2);
            if (two == "!=" || two == "<=" || two == ">=") {
                tokens.push_back({TokenType::Op, two});
                i += 2;
                continue;
            }
        }
        if (c == '=' || c == '<' || c == '>') {
            tokens.push_back({TokenType::Op, std::string(1, c)});
            ++i;
            continue;
        }

        // Quoted string literal ('...' or "...")
        if (c == '\'' || c == '"') {
            const char quote = c;
            ++i;
            std::string val;
            while (i < sql.size() && sql[i] != quote) {
                val.push_back(sql[i++]);
            }
            if (i >= sql.size()) {
                throw std::runtime_error("Unterminated string literal in SQL");
            }
            ++i; // consume closing quote
            tokens.push_back({TokenType::String, std::move(val)});
            continue;
        }

        // Integer literal (supports optional leading '-')
        if (std::isdigit(static_cast<unsigned char>(c)) ||
            (c == '-' && i + 1 < sql.size() && std::isdigit(static_cast<unsigned char>(sql[i + 1])))) {
            const std::size_t start = i++;
            while (i < sql.size() && std::isdigit(static_cast<unsigned char>(sql[i]))) {
                ++i;
            }
            tokens.push_back({TokenType::Number, sql.substr(start, i - start)});
            continue;
        }

        // Identifier or keyword
        if (std::isalpha(static_cast<unsigned char>(c)) || c == '_') {
            const std::size_t start = i++;
            while (i < sql.size() && (std::isalnum(static_cast<unsigned char>(sql[i])) || sql[i] == '_')) {
                ++i;
            }
            tokens.push_back({TokenType::Ident, sql.substr(start, i - start)});
            continue;
        }

        throw std::runtime_error(std::string("Unexpected character in SQL: ") + c);
    }

    tokens.push_back({TokenType::Eof, ""});
    return tokens;
}

// ============================================================================
// 2. AST & Recursive-Descent Parser
// ============================================================================
struct JoinClause {
    std::string right_table;
    std::string left_col;
    std::string right_col;
};

struct WhereClause {
    std::string col;
    std::string op;
    Value val;
};

struct QueryAST {
    bool explain = false;
    std::vector<std::string> select_cols;
    std::string from_table;
    std::optional<JoinClause> join;
    std::optional<WhereClause> where;
    std::optional<std::string> group_by;
    std::optional<std::size_t> limit;
};

class SQLParser {
public:
    explicit SQLParser(std::vector<Token> tokens) : tokens_(std::move(tokens)) {}

    QueryAST parse() {
        QueryAST ast;
        if (match_keyword("EXPLAIN")) {
            ast.explain = true;
        }
        expect_keyword("SELECT");
        ast.select_cols = parse_select_list();

        expect_keyword("FROM");
        ast.from_table = expect(TokenType::Ident, "Expected table name after FROM").text;

        if (match_keyword("JOIN")) {
            JoinClause jc;
            jc.right_table = expect(TokenType::Ident, "Expected table name after JOIN").text;
            expect_keyword("ON");
            jc.left_col = parse_col_ref();
            const Token op = expect(TokenType::Op, "Expected '=' in JOIN ON clause");
            if (op.text != "=") {
                throw std::runtime_error("Only '=' equi-joins are supported in ON clause");
            }
            jc.right_col = parse_col_ref();
            ast.join = std::move(jc);
        }

        if (match_keyword("WHERE")) {
            WhereClause wc;
            wc.col = parse_col_ref();
            wc.op = expect(TokenType::Op, "Expected comparison operator in WHERE").text;
            wc.val = parse_literal();
            ast.where = std::move(wc);
        }

        if (match_keyword("GROUP")) {
            expect_keyword("BY");
            ast.group_by = parse_col_ref();
        }

        if (match_keyword("LIMIT")) {
            const Token num = expect(TokenType::Number, "Expected integer after LIMIT");
            const long long limit_val = std::stoll(num.text);
            if (limit_val < 0) {
                throw std::runtime_error("LIMIT must be non-negative");
            }
            ast.limit = static_cast<std::size_t>(limit_val);
        }

        if (peek().type == TokenType::Semicolon) {
            advance();
        }
        if (peek().type != TokenType::Eof) {
            throw std::runtime_error("Unexpected trailing token: " + peek().text);
        }
        return ast;
    }

private:
    std::vector<Token> tokens_;
    std::size_t pos_ = 0;

    const Token& peek() const { return tokens_[pos_]; }
    const Token& advance() { return tokens_[pos_++]; }

    bool match_keyword(const std::string& kw) {
        if (peek().type == TokenType::Ident && to_upper(peek().text) == kw) {
            advance();
            return true;
        }
        return false;
    }

    void expect_keyword(const std::string& kw) {
        if (!match_keyword(kw)) {
            throw std::runtime_error("Expected keyword '" + kw + "', got '" + peek().text + "'");
        }
    }

    Token expect(TokenType type, const std::string& err) {
        if (peek().type != type) {
            throw std::runtime_error(err + " (got '" + peek().text + "')");
        }
        return advance();
    }

    std::string parse_col_ref() {
        std::string name = expect(TokenType::Ident, "Expected column name").text;
        if (peek().type == TokenType::Dot) {
            advance();
            name += "." + expect(TokenType::Ident, "Expected column name after '.'").text;
        }
        return name;
    }

    std::vector<std::string> parse_select_list() {
        if (peek().type == TokenType::Star) {
            advance();
            return {"*"};
        }

        std::vector<std::string> cols;
        while (true) {
            const std::string upper = (peek().type == TokenType::Ident) ? to_upper(peek().text) : "";
            if ((upper == "COUNT" || upper == "SUM") &&
                pos_ + 1 < tokens_.size() && tokens_[pos_ + 1].type == TokenType::LParen) {
                advance(); // COUNT / SUM
                advance(); // '('
                std::string arg;
                if (peek().type == TokenType::Star) {
                    advance();
                    arg = "*";
                } else {
                    arg = parse_col_ref();
                }
                expect(TokenType::RParen, "Expected ')' after aggregate argument");
                cols.push_back(upper + "(" + arg + ")");
            } else {
                cols.push_back(parse_col_ref());
            }

            if (peek().type == TokenType::Comma) {
                advance();
            } else {
                break;
            }
        }
        return cols;
    }

    Value parse_literal() {
        if (peek().type == TokenType::Number) {
            return static_cast<std::int64_t>(std::stoll(advance().text));
        }
        if (peek().type == TokenType::String) {
            return advance().text;
        }
        throw std::runtime_error("Expected literal value in WHERE clause (got '" + peek().text + "')");
    }
};

inline QueryAST parse_sql(const std::string& sql) {
    return SQLParser(tokenize(sql)).parse();
}

// ============================================================================
// 3. Planner + Optimizer (Point-Lookup Rewrite & Predicate Pushdown)
// ============================================================================
using Catalog = std::unordered_map<std::string, TableSchema>;

namespace detail {

struct QualifiedCol {
    std::optional<std::string> table;
    std::string col;
};

struct BoundColumn {
    std::string table;
    Column column;
};

inline QualifiedCol split_col_ref(const std::string& ref) {
    const std::size_t dot = ref.find('.');
    if (dot == std::string::npos) return {std::nullopt, ref};
    return {ref.substr(0, dot), ref.substr(dot + 1)};
}

inline std::optional<std::size_t> try_find_col(const std::vector<BoundColumn>& cols, const std::string& ref) {
    const auto [tbl, col_name] = split_col_ref(ref);
    std::optional<std::size_t> found;
    for (std::size_t i = 0; i < cols.size(); ++i) {
        if (cols[i].column.name != col_name) continue;
        if (tbl && cols[i].table != *tbl) continue;
        if (found) {
            throw std::runtime_error("Ambiguous column reference: " + ref);
        }
        found = i;
    }
    return found;
}

inline std::size_t find_col(const std::vector<BoundColumn>& cols, const std::string& ref) {
    auto idx = try_find_col(cols, ref);
    if (!idx) throw std::runtime_error("Unknown column: " + ref);
    return *idx;
}

inline std::vector<BoundColumn> bind_schema(const TableSchema& schema) {
    std::vector<BoundColumn> out;
    out.reserve(schema.columns.size());
    for (const auto& c : schema.columns) {
        out.push_back({schema.name, c});
    }
    return out;
}

template <typename T>
bool compare_typed(const T& lhs, const T& rhs, const std::string& op) {
    if (op == "=")  return lhs == rhs;
    if (op == "!=") return lhs != rhs;
    if (op == "<")  return lhs < rhs;
    if (op == ">")  return lhs > rhs;
    if (op == "<=") return lhs <= rhs;
    if (op == ">=") return lhs >= rhs;
    throw std::runtime_error("Unsupported operator: " + op);
}

inline FilterOp::Predicate make_predicate(std::size_t col_idx, ColType col_type, const WhereClause& wc) {
    if (col_type == ColType::Int) {
        if (!std::holds_alternative<std::int64_t>(wc.val)) {
            throw std::runtime_error("Type mismatch: expected integer literal for column " + wc.col);
        }
        const std::int64_t target = std::get<std::int64_t>(wc.val);
        const std::string op = wc.op;
        return [col_idx, target, op](const Row& r) {
            return compare_typed(std::get<std::int64_t>(r.values.at(col_idx)), target, op);
        };
    }

    if (!std::holds_alternative<std::string>(wc.val)) {
        throw std::runtime_error("Type mismatch: expected string literal for column " + wc.col);
    }
    const std::string target = std::get<std::string>(wc.val);
    const std::string op = wc.op;
    return [col_idx, target, op](const Row& r) {
        return compare_typed(std::get<std::string>(r.values.at(col_idx)), target, op);
    };
}

inline std::unique_ptr<Operator> build_table_source(LSMStore& store,
                                                    const TableSchema& schema,
                                                    const std::optional<WhereClause>& where,
                                                    std::vector<std::string>* plan_notes) {
    if (where) {
        const auto [tbl, col_name] = split_col_ref(where->col);
        (void)tbl;
        const std::size_t col_idx = schema.col_index(col_name);

        // Rule A: Point-Lookup Rewrite when filtering on primary key (col 0) with '='
        if (col_idx == 0 && where->op == "=" && std::holds_alternative<std::int64_t>(where->val)) {
            const std::int64_t pk = std::get<std::int64_t>(where->val);
            if (plan_notes) {
                plan_notes->push_back("[Opt] Rule A (Point-Lookup Rewrite): " + schema.name +
                                      " PK=" + std::to_string(pk) + " -> PointLookupOp (LSMStore::get)");
            }
            return std::make_unique<PointLookupOp>(store, schema, pk);
        }

        auto scan = std::make_unique<TableScanOp>(store, schema);
        auto pred = make_predicate(col_idx, schema.columns[col_idx].type, *where);
        const std::string val_str = std::holds_alternative<std::int64_t>(where->val)
            ? std::to_string(std::get<std::int64_t>(where->val))
            : ("'" + std::get<std::string>(where->val) + "'");
        return std::make_unique<FilterOp>(
            std::move(scan), std::move(pred), col_name + " " + where->op + " " + val_str);
    }

    return std::make_unique<TableScanOp>(store, schema);
}

inline std::optional<std::string> parse_agg_col(const std::string& expr, const std::string& func) {
    const std::string prefix = func + "(";
    if (expr.size() > prefix.size() + 1 &&
        expr.compare(0, prefix.size(), prefix) == 0 &&
        expr.back() == ')') {
        return expr.substr(prefix.size(), expr.size() - prefix.size() - 1);
    }
    return std::nullopt;
}

} // namespace detail

inline std::unique_ptr<Operator> build_plan(LSMStore& store,
                                            const Catalog& catalog,
                                            const QueryAST& ast,
                                            std::vector<std::string>* plan_notes = nullptr) {
    auto cat_it = catalog.find(ast.from_table);
    if (cat_it == catalog.end()) {
        throw std::runtime_error("Unknown table: " + ast.from_table);
    }
    const TableSchema& left_schema = cat_it->second;

    std::unique_ptr<Operator> root;
    std::vector<detail::BoundColumn> active_cols;

    if (!ast.join) {
        active_cols = detail::bind_schema(left_schema);
        root = detail::build_table_source(store, left_schema, ast.where, plan_notes);
    } else {
        auto right_it = catalog.find(ast.join->right_table);
        if (right_it == catalog.end()) {
            throw std::runtime_error("Unknown table in JOIN: " + ast.join->right_table);
        }
        const TableSchema& right_schema = right_it->second;

        const auto left_bound = detail::bind_schema(left_schema);
        const auto right_bound = detail::bind_schema(right_schema);

        // Rule B: Predicate Pushdown below HashJoinOp
        std::optional<WhereClause> left_where;
        std::optional<WhereClause> right_where;
        if (ast.where) {
            const auto in_left = detail::try_find_col(left_bound, ast.where->col);
            const auto in_right = detail::try_find_col(right_bound, ast.where->col);
            if (in_left && !in_right) {
                left_where = ast.where;
                if (plan_notes) {
                    plan_notes->push_back("[Opt] Rule B (Predicate Pushdown): pushed WHERE " +
                                          ast.where->col + " " + ast.where->op + " ... below HashJoin onto " +
                                          left_schema.name);
                }
            } else if (in_right && !in_left) {
                right_where = ast.where;
                if (plan_notes) {
                    plan_notes->push_back("[Opt] Rule B (Predicate Pushdown): pushed WHERE " +
                                          ast.where->col + " " + ast.where->op + " ... below HashJoin onto " +
                                          right_schema.name);
                }
            } else if (in_left && in_right) {
                throw std::runtime_error("Ambiguous WHERE column in JOIN (qualify with table name): " +
                                         ast.where->col);
            } else {
                throw std::runtime_error("Unknown WHERE column: " + ast.where->col);
            }
        }

        auto left_op = detail::build_table_source(store, left_schema, left_where, plan_notes);
        auto right_op = detail::build_table_source(store, right_schema, right_where, plan_notes);

        const std::size_t left_key_idx = detail::find_col(left_bound, ast.join->left_col);
        const std::size_t right_key_idx = detail::find_col(right_bound, ast.join->right_col);

        root = std::make_unique<HashJoinOp>(
            std::move(left_op), std::move(right_op), left_key_idx, right_key_idx);

        active_cols = left_bound;
        active_cols.insert(active_cols.end(), right_bound.begin(), right_bound.end());
    }

    if (ast.group_by) {
        const std::size_t group_idx = detail::find_col(active_cols, *ast.group_by);
        std::optional<std::size_t> sum_idx;
        std::string agg_name = "COUNT(*)";
        for (const auto& sel : ast.select_cols) {
            if (auto sum_col = detail::parse_agg_col(sel, "SUM")) {
                sum_idx = detail::find_col(active_cols, *sum_col);
                agg_name = sel;
                break;
            }
        }

        const detail::BoundColumn group_col = active_cols[group_idx];
        root = std::make_unique<HashAggregateOp>(std::move(root), group_idx, sum_idx);
        active_cols = {group_col, {"", {agg_name, ColType::Int}}};
    }

    if (!(ast.select_cols.size() == 1 && ast.select_cols[0] == "*")) {
        std::vector<std::size_t> proj_indices;
        proj_indices.reserve(ast.select_cols.size());
        for (const auto& sel : ast.select_cols) {
            if (ast.group_by && (sel == "COUNT(*)" || detail::parse_agg_col(sel, "SUM").has_value())) {
                proj_indices.push_back(1);
            } else {
                proj_indices.push_back(detail::find_col(active_cols, sel));
            }
        }
        root = std::make_unique<ProjectOp>(std::move(root), std::move(proj_indices));
    }

    if (ast.limit) {
        root = std::make_unique<LimitOp>(std::move(root), *ast.limit);
    }

    return root;
}

inline std::string explain_sql(LSMStore& store,
                               const Catalog& catalog,
                               const std::string& sql,
                               std::ostream& os = std::cout) {
    const QueryAST ast = parse_sql(sql);
    std::vector<std::string> plan_notes;
    auto plan = build_plan(store, catalog, ast, &plan_notes);

    std::ostringstream oss;
    for (const auto& note : plan_notes) {
        oss << note << '\n';
    }
    oss << format_plan(*plan);
    const std::string text = oss.str();
    os << text;
    return text;
}

inline std::vector<Row> execute_sql(LSMStore& store,
                                    const Catalog& catalog,
                                    const std::string& sql) {
    const QueryAST ast = parse_sql(sql);
    auto plan = build_plan(store, catalog, ast);
    std::vector<Row> rows;
    plan->open();
    while (auto row = plan->next()) {
        rows.push_back(std::move(*row));
    }
    plan->close();
    return rows;
}
