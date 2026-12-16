#include <cassert>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#include "sql_parser.hpp"

namespace {

struct TestEnv {
    TableSchema users{
        "users",
        {{"id", ColType::Int}, {"name", ColType::Str}, {"age", ColType::Int}, {"city", ColType::Str}}
    };
    TableSchema orders{
        "orders",
        {{"id", ColType::Int}, {"user_id", ColType::Int}, {"amount", ColType::Int}}
    };
    Catalog catalog{
        {"users", users},
        {"orders", orders}
    };

    void seed(LSMStore& store) const {
        insert_row(store, users, Row{{1, std::string("Harsh"), 22, std::string("Gurugram")}});
        insert_row(store, users, Row{{2, std::string("Aman"),  19, std::string("Delhi")}});
        insert_row(store, users, Row{{3, std::string("Riya"),  25, std::string("Mumbai")}});
        insert_row(store, users, Row{{4, std::string("Kabir"), 28, std::string("Gurugram")}});
        insert_row(store, users, Row{{5, std::string("Neha"),  20, std::string("Pune")}});

        insert_row(store, orders, Row{{101, 1, 500}});
        insert_row(store, orders, Row{{102, 3, 1200}});
        insert_row(store, orders, Row{{103, 1, 300}});
        insert_row(store, orders, Row{{104, 4, 750}});
        insert_row(store, orders, Row{{105, 99, 400}}); // unmatched order
    }
};

std::vector<Row> collect(Operator& op) {
    std::vector<Row> out;
    op.open();
    while (auto row = op.next()) {
        out.push_back(std::move(*row));
    }
    op.close();
    return out;
}

void test_scan_filter_project_limit(LSMStore& store, const TestEnv& env) {
    const std::size_t age_idx = env.users.col_index("age");
    const std::size_t name_idx = env.users.col_index("name");
    const std::size_t city_idx = env.users.col_index("city");

    auto scan = std::make_unique<TableScanOp>(store, env.users);
    auto filter = std::make_unique<FilterOp>(
        std::move(scan),
        [age_idx](const Row& r) { return std::get<std::int64_t>(r.values.at(age_idx)) > 21; },
        "age > 21"
    );
    auto project = std::make_unique<ProjectOp>(
        std::move(filter), std::vector<std::size_t>{name_idx, city_idx});
    auto limit = std::make_unique<LimitOp>(std::move(project), 2);

    const auto rows = collect(*limit);
    assert(rows.size() == 2);
    assert(std::get<std::string>(rows[0].values[0]) == "Harsh");
    assert(std::get<std::string>(rows[0].values[1]) == "Gurugram");
    assert(std::get<std::string>(rows[1].values[0]) == "Riya");
    assert(std::get<std::string>(rows[1].values[1]) == "Mumbai");
}

void test_hash_join_and_aggregates(LSMStore& store, const TestEnv& env) {
    auto join = std::make_unique<HashJoinOp>(
        std::make_unique<TableScanOp>(store, env.users),
        std::make_unique<TableScanOp>(store, env.orders),
        env.users.col_index("id"),
        env.orders.col_index("user_id")
    );
    auto join_proj = std::make_unique<ProjectOp>(
        std::move(join),
        std::vector<std::size_t>{
            env.users.col_index("name"),
            env.users.columns.size() + env.orders.col_index("amount")
        }
    );

    const auto joined = collect(*join_proj);
    assert(joined.size() == 4); // 105 (user_id=99) must not match
    assert(std::get<std::string>(joined[0].values[0]) == "Harsh");
    assert(std::get<std::int64_t>(joined[0].values[1]) == 500);
    assert(std::get<std::string>(joined[2].values[0]) == "Harsh");
    assert(std::get<std::int64_t>(joined[2].values[1]) == 300);

    // COUNT(*) GROUP BY city
    auto agg_count = std::make_unique<HashAggregateOp>(
        std::make_unique<TableScanOp>(store, env.users),
        env.users.col_index("city")
    );
    const auto city_counts = collect(*agg_count);
    std::unordered_map<std::string, std::int64_t> count_map;
    for (const auto& r : city_counts) {
        count_map[std::get<std::string>(r.values[0])] = std::get<std::int64_t>(r.values[1]);
    }
    assert(count_map.size() == 4);
    assert(count_map.at("Gurugram") == 2);
    assert(count_map.at("Mumbai") == 1);
    assert(count_map.at("Delhi") == 1);
    assert(count_map.at("Pune") == 1);

    // SUM(amount) GROUP BY user_id
    auto agg_sum = std::make_unique<HashAggregateOp>(
        std::make_unique<TableScanOp>(store, env.orders),
        env.orders.col_index("user_id"),
        env.orders.col_index("amount")
    );
    const auto user_sums = collect(*agg_sum);
    std::unordered_map<std::int64_t, std::int64_t> sum_map;
    for (const auto& r : user_sums) {
        sum_map[std::get<std::int64_t>(r.values[0])] = std::get<std::int64_t>(r.values[1]);
    }
    assert(sum_map.at(1) == 800);
    assert(sum_map.at(3) == 1200);
    assert(sum_map.at(4) == 750);
}

void test_sql_parser_and_optimizer(LSMStore& store, const TestEnv& env) {
    // 1. Point-Lookup Rewrite: WHERE id = 3 must use PointLookupOp, not TableScanOp
    {
        std::ostringstream oss;
        const std::string plan_str = explain_sql(
            store, env.catalog, "EXPLAIN SELECT name, city FROM users WHERE id = 3;", oss);
        assert(plan_str.find("PointLookup(users, pk=3)") != std::string::npos);
        assert(plan_str.find("TableScan(users)") == std::string::npos);

        const auto rows = execute_sql(store, env.catalog, "SELECT name, city FROM users WHERE id = 3;");
        assert(rows.size() == 1);
        assert(std::get<std::string>(rows[0].values[0]) == "Riya");
        assert(std::get<std::string>(rows[0].values[1]) == "Mumbai");

        // Missing primary key returns 0 rows cleanly
        const auto missing = execute_sql(store, env.catalog, "SELECT name FROM users WHERE id = 999;");
        assert(missing.empty());
    }

    // 2. Predicate Pushdown: Filter(age > 21) must sit BELOW HashJoin in the physical plan
    {
        std::ostringstream oss;
        const std::string plan_str = explain_sql(
            store,
            env.catalog,
            "EXPLAIN SELECT name, amount FROM users JOIN orders ON id = user_id WHERE age > 21 LIMIT 3;",
            oss
        );
        const std::size_t join_pos = plan_str.find("HashJoin(");
        const std::size_t filter_pos = plan_str.find("Filter(age > 21)");
        const std::size_t scan_users_pos = plan_str.find("TableScan(users)");
        assert(join_pos != std::string::npos);
        assert(filter_pos != std::string::npos);
        assert(scan_users_pos != std::string::npos);
        assert(join_pos < filter_pos && filter_pos < scan_users_pos);

        const auto rows = execute_sql(
            store,
            env.catalog,
            "SELECT name, amount FROM users JOIN orders ON id = user_id WHERE age > 21 LIMIT 3;"
        );
        assert(rows.size() == 3);
        assert(std::get<std::string>(rows[0].values[0]) == "Harsh");
        assert(std::get<std::int64_t>(rows[0].values[1]) == 500);
        assert(std::get<std::string>(rows[1].values[0]) == "Riya");
        assert(std::get<std::int64_t>(rows[1].values[1]) == 1200);
        assert(std::get<std::string>(rows[2].values[0]) == "Harsh");
        assert(std::get<std::int64_t>(rows[2].values[1]) == 300);
    }

    // 3. String literal WHERE + SELECT * + GROUP BY via SQL
    {
        const auto gurugram = execute_sql(store, env.catalog, "SELECT * FROM users WHERE city = 'Gurugram';");
        assert(gurugram.size() == 2);

        const auto agg = execute_sql(
            store, env.catalog, "SELECT name, SUM(amount) FROM users JOIN orders ON id = user_id GROUP BY name;");
        std::unordered_map<std::string, std::int64_t> totals;
        for (const auto& r : agg) {
            totals[std::get<std::string>(r.values[0])] = std::get<std::int64_t>(r.values[1]);
        }
        assert(totals.at("Harsh") == 800);
        assert(totals.at("Riya") == 1200);
        assert(totals.at("Kabir") == 750);
    }
}

} // namespace

int main() {
    const std::filesystem::path test_dir = "test_qe_data";
    std::filesystem::remove_all(test_dir);

    {
        LSMStore store(4, 2, test_dir);
        TestEnv env;
        env.seed(store);

        test_scan_filter_project_limit(store, env);
        test_hash_join_and_aggregates(store, env);
        test_sql_parser_and_optimizer(store, env);
    }

    std::filesystem::remove_all(test_dir);
    std::cout << "All mini-query-engine tests passed!\n";
    return 0;
}
