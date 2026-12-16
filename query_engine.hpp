#pragma once

#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>
#include <unordered_map>

#include "lsm_store.hpp"

enum class ColType { Int, Str };

struct Column {
    std::string name;
    ColType type;
};

using Value = std::variant<std::int64_t, std::string>;

struct Row {
    std::vector<Value> values;
};

struct TableSchema {
    std::string name;
    std::vector<Column> columns; // Column 0 is treated as Int primary key

    std::size_t col_index(const std::string& col_name) const {
        for (std::size_t i = 0; i < columns.size(); ++i) {
            if (columns[i].name == col_name) return i;
        }
        throw std::runtime_error("Unknown column: " + col_name);
    }

    std::string encode_key(std::int64_t id) const {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%06lld", static_cast<long long>(id));
        return name + ":" + buf;
    }

    std::string encode_row(const Row& row) const {
        if (row.values.size() != columns.size()) {
            throw std::runtime_error("Row column count mismatch");
        }
        std::ostringstream oss;
        for (std::size_t i = 0; i < row.values.size(); ++i) {
            if (i > 0) oss << '|';
            if (columns[i].type == ColType::Int) {
                oss << std::get<std::int64_t>(row.values[i]);
            } else {
                oss << std::get<std::string>(row.values[i]);
            }
        }
        return oss.str();
    }

    Row decode_row(const std::string& encoded) const {
        Row row;
        row.values.reserve(columns.size());
        std::stringstream ss(encoded);
        std::string token;
        std::size_t idx = 0;

        while (std::getline(ss, token, '|')) {
            if (idx >= columns.size()) break;
            if (columns[idx].type == ColType::Int) {
                row.values.emplace_back(std::stoll(token));
            } else {
                row.values.emplace_back(token);
            }
            ++idx;
        }
        if (idx != columns.size()) {
            throw std::runtime_error("Corrupt row encoding: " + encoded);
        }
        return row;
    }
};

// Helper to insert typed rows into LSMStore
inline void insert_row(LSMStore& store, const TableSchema& schema, const Row& row) {
    std::int64_t pk = std::get<std::int64_t>(row.values[0]);
    store.put(schema.encode_key(pk), schema.encode_row(row));
}

// ============================================================================
// Volcano Iterator Base Interface
// ============================================================================
class Operator {
public:
    virtual ~Operator() = default;
    virtual void open() = 0;
    virtual std::optional<Row> next() = 0;
    virtual void close() = 0;
    virtual std::string describe() const = 0;
    virtual std::vector<const Operator*> children() const { return {}; }
};

// 1. TableScan: Pulls rows for a single table from LSMStore
class TableScanOp : public Operator {
public:
    TableScanOp(LSMStore& store, TableSchema schema)
        : store_(store), schema_(std::move(schema)) {}

    void open() override {
        records_ = store_.scan(schema_.name + ":", schema_.name + ":\xff");
        cursor_ = 0;
    }

    std::optional<Row> next() override {
        if (cursor_ >= records_.size()) return std::nullopt;
        return schema_.decode_row(records_[cursor_++].second);
    }

    void close() override {
        records_.clear();
        cursor_ = 0;
    }

    std::string describe() const override {
        return "TableScan(" + schema_.name + ")";
    }

private:
    LSMStore& store_;
    TableSchema schema_;
    std::vector<std::pair<std::string, std::string>> records_;
    std::size_t cursor_ = 0;
};

// 2. Filter: Keeps only rows matching a predicate
class FilterOp : public Operator {
public:
    using Predicate = std::function<bool(const Row&)>;

    FilterOp(std::unique_ptr<Operator> child, Predicate pred, std::string label = "predicate")
        : child_(std::move(child)), pred_(std::move(pred)), label_(std::move(label)) {}

    void open() override { child_->open(); }

    std::optional<Row> next() override {
        while (auto row = child_->next()) {
            if (pred_(*row)) return row;
        }
        return std::nullopt;
    }

    void close() override { child_->close(); }

    std::string describe() const override {
        return "Filter(" + label_ + ")";
    }

    std::vector<const Operator*> children() const override {
        return {child_.get()};
    }

private:
    std::unique_ptr<Operator> child_;
    Predicate pred_;
    std::string label_;
};

// 3. Project: Selects a subset of columns by index
class ProjectOp : public Operator {
public:
    ProjectOp(std::unique_ptr<Operator> child, std::vector<std::size_t> col_indices)
        : child_(std::move(child)), col_indices_(std::move(col_indices)) {}

    void open() override { child_->open(); }

    std::optional<Row> next() override {
        auto row = child_->next();
        if (!row) return std::nullopt;

        Row projected;
        projected.values.reserve(col_indices_.size());
        for (std::size_t idx : col_indices_) {
            projected.values.push_back(row->values.at(idx));
        }
        return projected;
    }

    void close() override { child_->close(); }

    std::string describe() const override {
        std::string out = "Project(cols=[";
        for (std::size_t i = 0; i < col_indices_.size(); ++i) {
            if (i > 0) out += ", ";
            out += std::to_string(col_indices_[i]);
        }
        out += "])";
        return out;
    }

    std::vector<const Operator*> children() const override {
        return {child_.get()};
    }

private:
    std::unique_ptr<Operator> child_;
    std::vector<std::size_t> col_indices_;
};

// 4. Limit: Stops execution after emitting `limit` rows
class LimitOp : public Operator {
public:
    LimitOp(std::unique_ptr<Operator> child, std::size_t limit)
        : child_(std::move(child)), limit_(limit) {}

    void open() override {
        count_ = 0;
        child_->open();
    }

    std::optional<Row> next() override {
        if (count_ >= limit_) return std::nullopt;
        auto row = child_->next();
        if (!row) return std::nullopt;
        ++count_;
        return row;
    }

    void close() override { child_->close(); }

    std::string describe() const override {
        return "Limit(" + std::to_string(limit_) + ")";
    }

    std::vector<const Operator*> children() const override {
        return {child_.get()};
    }

private:
    std::unique_ptr<Operator> child_;
    std::size_t limit_;
    std::size_t count_ = 0;
};

// 5. HashJoin: Equi-join between left and right operators on key column indices
class HashJoinOp : public Operator {
public:
    HashJoinOp(std::unique_ptr<Operator> left,
               std::unique_ptr<Operator> right,
               std::size_t left_key_idx,
               std::size_t right_key_idx)
        : left_(std::move(left)),
          right_(std::move(right)),
          left_key_idx_(left_key_idx),
          right_key_idx_(right_key_idx) {}

    void open() override {
        hash_table_.clear();
        pending_matches_.clear();
        match_cursor_ = 0;
        current_right_.reset();

        left_->open();
        right_->open();

        while (auto row = left_->next()) {
            hash_table_[row->values.at(left_key_idx_)].push_back(std::move(*row));
        }
    }

    std::optional<Row> next() override {
        while (match_cursor_ >= pending_matches_.size()) {
            current_right_ = right_->next();
            if (!current_right_) return std::nullopt;

            auto it = hash_table_.find(current_right_->values.at(right_key_idx_));
            if (it != hash_table_.end()) {
                pending_matches_ = it->second;
                match_cursor_ = 0;
            }
        }

        const Row& left_row = pending_matches_[match_cursor_++];
        Row combined;
        combined.values.reserve(left_row.values.size() + current_right_->values.size());
        combined.values.insert(combined.values.end(), left_row.values.begin(), left_row.values.end());
        combined.values.insert(combined.values.end(), current_right_->values.begin(), current_right_->values.end());
        return combined;
    }

    void close() override {
        hash_table_.clear();
        pending_matches_.clear();
        match_cursor_ = 0;
        current_right_.reset();
        left_->close();
        right_->close();
    }

    std::string describe() const override {
        return "HashJoin(left_key=" + std::to_string(left_key_idx_) +
               ", right_key=" + std::to_string(right_key_idx_) + ")";
    }

    std::vector<const Operator*> children() const override {
        return {left_.get(), right_.get()};
    }

private:
    std::unique_ptr<Operator> left_;
    std::unique_ptr<Operator> right_;
    std::size_t left_key_idx_;
    std::size_t right_key_idx_;

    std::unordered_map<Value, std::vector<Row>> hash_table_;
    std::vector<Row> pending_matches_;
    std::size_t match_cursor_ = 0;
    std::optional<Row> current_right_;
};

// 6. HashAggregate: GROUP BY group_col_idx with COUNT(*) or SUM(sum_col_idx)
class HashAggregateOp : public Operator {
public:
    HashAggregateOp(std::unique_ptr<Operator> child,
                    std::size_t group_col_idx,
                    std::optional<std::size_t> sum_col_idx = std::nullopt)
        : child_(std::move(child)),
          group_col_idx_(group_col_idx),
          sum_col_idx_(sum_col_idx) {}

    void open() override {
        results_.clear();
        cursor_ = 0;
        child_->open();

        std::unordered_map<Value, std::int64_t> groups;
        while (auto row = child_->next()) {
            const Value& key = row->values.at(group_col_idx_);
            if (!sum_col_idx_.has_value()) {
                groups[key] += 1;
            } else {
                groups[key] += std::get<std::int64_t>(row->values.at(*sum_col_idx_));
            }
        }

        results_.reserve(groups.size());
        for (const auto& [key, agg_val] : groups) {
            results_.push_back(Row{{key, agg_val}});
        }
    }

    std::optional<Row> next() override {
        if (cursor_ >= results_.size()) return std::nullopt;
        return results_[cursor_++];
    }

    void close() override {
        results_.clear();
        cursor_ = 0;
        child_->close();
    }

    std::string describe() const override {
        const std::string agg = sum_col_idx_
            ? ("SUM(col=" + std::to_string(*sum_col_idx_) + ")")
            : "COUNT(*)";
        return "HashAggregate(group_col=" + std::to_string(group_col_idx_) + ", " + agg + ")";
    }

    std::vector<const Operator*> children() const override {
        return {child_.get()};
    }

private:
    std::unique_ptr<Operator> child_;
    std::size_t group_col_idx_;
    std::optional<std::size_t> sum_col_idx_;

    std::vector<Row> results_;
    std::size_t cursor_ = 0;
};

// 7. PointLookup: Direct primary-key lookup via LSMStore::get (MemTable + Bloom filter)
class PointLookupOp : public Operator {
public:
    PointLookupOp(LSMStore& store, TableSchema schema, std::int64_t pk)
        : store_(store), schema_(std::move(schema)), pk_(pk) {}

    void open() override {
        record_ = store_.get(schema_.encode_key(pk_));
        emitted_ = false;
    }

    std::optional<Row> next() override {
        if (emitted_ || !record_) return std::nullopt;
        emitted_ = true;
        return schema_.decode_row(*record_);
    }

    void close() override {
        record_.reset();
        emitted_ = false;
    }

    std::string describe() const override {
        return "PointLookup(" + schema_.name + ", pk=" + std::to_string(pk_) + ")";
    }

private:
    LSMStore& store_;
    TableSchema schema_;
    std::int64_t pk_;
    std::optional<std::string> record_;
    bool emitted_ = false;
};

inline void format_plan_impl(const Operator& op, int indent, std::ostringstream& oss) {
    for (int i = 0; i < indent; ++i) oss << "  ";
    if (indent > 0) oss << "-> ";
    oss << op.describe() << '\n';
    for (const Operator* child : op.children()) {
        if (child) format_plan_impl(*child, indent + 1, oss);
    }
}

inline std::string format_plan(const Operator& op) {
    std::ostringstream oss;
    format_plan_impl(op, 0, oss);
    return oss.str();
}