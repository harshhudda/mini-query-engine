#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

#include "sql_parser.hpp"

void print_row(const Row& row) {
    for (std::size_t i = 0; i < row.values.size(); ++i) {
        if (i > 0) std::cout << " | ";
        std::visit([](const auto& val) { std::cout << val; }, row.values[i]);
    }
    std::cout << '\n';
}

void run_sql(LSMStore& store, const Catalog& catalog, const std::string& sql) {
    std::cout << "\nSQL> " << sql << '\n';
    const QueryAST ast = parse_sql(sql);
    if (ast.explain) {
        explain_sql(store, catalog, sql, std::cout);
        return;
    }

    const std::vector<Row> rows = execute_sql(store, catalog, sql);
    for (const auto& row : rows) {
        print_row(row);
    }
}

int main() {
    std::filesystem::remove_all("qe_data");

    {
        LSMStore store(4, 2, "qe_data");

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

        insert_row(store, users, Row{{1, std::string("Harsh"), 22, std::string("Gurugram")}});
        insert_row(store, users, Row{{2, std::string("Aman"),  19, std::string("Delhi")}});
        insert_row(store, users, Row{{3, std::string("Riya"),  25, std::string("Mumbai")}});
        insert_row(store, users, Row{{4, std::string("Kabir"), 28, std::string("Gurugram")}});
        insert_row(store, users, Row{{5, std::string("Neha"),  20, std::string("Pune")}});

        insert_row(store, orders, Row{{101, 1, 500}});  // Harsh
        insert_row(store, orders, Row{{102, 3, 1200}}); // Riya
        insert_row(store, orders, Row{{103, 1, 300}});  // Harsh
        insert_row(store, orders, Row{{104, 4, 750}});  // Kabir
        insert_row(store, orders, Row{{105, 2, 200}});  // Aman (age 19)

        // 1. Point-Lookup Rewrite (EXPLAIN + execute)
        run_sql(store, catalog, "EXPLAIN SELECT name, city FROM users WHERE id = 3;");
        run_sql(store, catalog, "SELECT name, city FROM users WHERE id = 3;");

        // 2. JOIN + Predicate Pushdown + LIMIT (EXPLAIN + execute)
        run_sql(store, catalog, "EXPLAIN SELECT name, amount FROM users JOIN orders ON id = user_id WHERE age > 21 LIMIT 3;");
        run_sql(store, catalog, "SELECT name, amount FROM users JOIN orders ON id = user_id WHERE age > 21 LIMIT 3;");

        // 3. String literal WHERE
        run_sql(store, catalog, "SELECT name, age FROM users WHERE city = 'Gurugram';");

        // 4. GROUP BY COUNT(*) and JOIN + SUM(amount)
        run_sql(store, catalog, "SELECT city, COUNT(*) FROM users GROUP BY city;");
        run_sql(store, catalog, "SELECT name, SUM(amount) FROM users JOIN orders ON id = user_id GROUP BY name;");
    }

    std::filesystem::remove_all("qe_data");
    return 0;
}
