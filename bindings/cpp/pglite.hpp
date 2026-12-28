#pragma once

#include <pglite.h>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace pglite {
using Value = std::optional<std::string>;
using Row = std::vector<Value>;

struct Result {
    std::vector<std::string> columns;
    std::vector<Row> rows;
};

class Error : public std::runtime_error {
public:
    const std::string sqlstate;
    Error(const char* message, const char* code = nullptr)
        : std::runtime_error(message ? message : "pglite query failed"),
          sqlstate(code ? code : "") {}
};

class Database {
    pglite_database db_ = nullptr;
    pglite_connection conn_ = nullptr;

    static const char* text(const std::string& s) {
        if (s.find('\0') != std::string::npos)
            throw std::invalid_argument("embedded NUL");
        return s.c_str();
    }

public:
    explicit Database(const std::string& path) {
        if (pglite_open(text(path), &db_) != PGLITE_SUCCESS)
            throw Error("pglite_open failed");
        if (pglite_connect(db_, &conn_) != PGLITE_SUCCESS) {
            pglite_shutdown(&db_);
            throw Error("pglite_connect failed");
        }
    }

    Database(const Database&) = delete;
    Database& operator=(const Database&) = delete;
    ~Database() { close(); }

    void close() noexcept {
        pglite_disconnect(&conn_);
        if (db_) pglite_shutdown(&db_);
    }

    Result query(const std::string& sql, const Row& params = {}) const {
        if (!conn_) throw Error("database is closed");
        std::vector<const char*> args;
        for (const auto& p : params) args.push_back(p ? text(*p) : nullptr);
        struct NativeResult {
            pglite_result value = nullptr;
            ~NativeResult() { pglite_destroy_result(&value); }
        } native;
        char* message = nullptr;
        if (pglite_query_params(conn_, text(sql), args.data(), args.size(),
                                &native.value, &message) != PGLITE_SUCCESS) {
            std::unique_ptr<char, decltype(&pglite_free_error)> owner(message, pglite_free_error);
            throw Error(message, pglite_error_sqlstate(conn_));
        }

        Result result;
        const auto n = pglite_result_column_count(native.value);
        for (int c = 0; c < n; ++c)
            result.columns.emplace_back(pglite_result_column_name(native.value, c));
        for (int64_t r = 0; r < pglite_result_row_count(native.value); ++r) {
            auto& row = result.rows.emplace_back();
            for (int c = 0; c < n; ++c) {
                auto v = pglite_value_text(native.value, c, r);
                row.emplace_back(v ? Value(v) : std::nullopt);
            }
        }
        return result;
    }
};
} // namespace pglite
