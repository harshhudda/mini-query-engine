# Mini Query Engine (C++17)

A lightweight SQL query engine built on top of a custom persistent LSM-Tree key-value store ([LSMStore](https://github.com/harshhudda/lsm-storage-engine)).

## Architecture

```text
SQL Query String
   │
   ▼  tokenize() + SQLParser (sql_parser.hpp)
QueryAST
   │
   ▼  build_plan() — Rule-Based Optimizer (sql_parser.hpp)
Volcano Operator Tree (query_engine.hpp)
   │   ├── LimitOp / ProjectOp / FilterOp
   │   ├── HashJoinOp / HashAggregateOp
   │   └── TableScanOp / PointLookupOp
   ▼  open() -> next() -> close()
LSMStore (lsm_store.hpp)
   └── WAL + MemTable + SSTables (Sparse Index + Bloom Filters)
```

## Files

- [lsm_store.hpp](lsm_store.hpp) — Persistent LSM-Tree KV engine from [LSMStore](https://github.com/harshhudda/lsm-storage-engine) (WAL, MemTable, SSTable flush, sparse index, Bloom filter, compaction).
- [query_engine.hpp](query_engine.hpp) — Typed schema encoding (`TableSchema`) and Volcano iterator operators (`TableScanOp`, `PointLookupOp`, `FilterOp`, `ProjectOp`, `LimitOp`, `HashJoinOp`, `HashAggregateOp`, `format_plan`).
- [sql_parser.hpp](sql_parser.hpp) — SQL lexer, recursive-descent AST parser, LSM-aware optimizer, `explain_sql`, and `execute_sql`.
- [main.cpp](main.cpp) — End-to-end demo running `EXPLAIN` and SQL queries.
- [tests.cpp](tests.cpp) — Unit and integration tests for operators, parser, and optimizer rewrites.

## LSM-Aware Optimizer Rules

1. **Point-Lookup Rewrite (`PointLookupOp`):**
   An equality predicate on a table's primary key (column `0`, e.g. `WHERE id = 3`) rewrites `FilterOp(TableScanOp)` into `PointLookupOp`, calling `LSMStore::get()` directly to leverage the MemTable and SSTable Bloom filters instead of scanning the table.
2. **Predicate Pushdown:**
   When a query combines `JOIN` and `WHERE`, `FilterOp` (or `PointLookupOp` for PK equality) is pushed below `HashJoinOp` onto whichever child table owns the predicate column so fewer rows enter the join build/probe phases.

## Example `EXPLAIN` Output

```text
SQL> EXPLAIN SELECT name, city FROM users WHERE id = 3;
[Opt] Rule A (Point-Lookup Rewrite): users PK=3 -> PointLookupOp (LSMStore::get)
Project(cols=[1, 3])
  -> PointLookup(users, pk=3)

SQL> EXPLAIN SELECT name, amount FROM users JOIN orders ON id = user_id WHERE age > 21 LIMIT 3;
[Opt] Rule B (Predicate Pushdown): pushed WHERE age > ... below HashJoin onto users
Limit(3)
  -> Project(cols=[1, 6])
    -> HashJoin(left_key=0, right_key=1)
      -> Filter(age > 21)
        -> TableScan(users)
      -> TableScan(orders)
```

## Build & Run

```bash
# Linux / macOS
g++ -std=c++17 -O2 -Wall -Wextra -Wpedantic main.cpp -o main && ./main
g++ -std=c++17 -O2 -Wall -Wextra -Wpedantic tests.cpp -o tests && ./tests
```

```powershell
# Windows (PowerShell)
g++ -std=c++17 -O2 -Wall -Wextra -Wpedantic main.cpp -o main.exe; .\main.exe
g++ -std=c++17 -O2 -Wall -Wextra -Wpedantic tests.cpp -o tests.exe; .\tests.exe
```
