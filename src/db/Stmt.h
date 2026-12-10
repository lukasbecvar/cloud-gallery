#pragma once

#include "core/Log.h"
#include <sqlite3.h>
#include <cstdint>
#include <string>
#include <variant>

namespace cg
{
    class Stmt
    {
        public:
            using Value = std::variant<std::monostate, int64_t, double, std::string>;
            Stmt(sqlite3 *db, const std::string &sql): m_db(db)
            {
                if (sqlite3_prepare_v2(db, sql.c_str(), int(sql.size()), &m_s, nullptr) != SQLITE_OK)
                {
                    log::warn("db", std::string("cannot prepare statement: ") + sqlite3_errmsg(db));
                    m_s = nullptr;
                }
            }
            ~Stmt() { sqlite3_finalize(m_s); }
            Stmt(const Stmt &) = delete;
            Stmt &operator=(const Stmt &) = delete;
            static Value nullIfEmpty(const std::string &s) { return s.empty() ? Value() : Value(s); }
            template <typename... Args> Stmt &bind(Args &&...args)
            {
                int i = 1;
                (bindOne(i++, std::forward<Args>(args)), ...);
                return *this;
            }

            // one value at a 1-based position (lists whose length is known only at run time)
            Stmt &bindAt(int index, const std::string &value)
            {
                bindOne(index, value);
                return *this;
            }
            Stmt &bindAt(int index, int64_t value)
            {
                bindOne(index, value);
                return *this;
            }

            bool step() { return m_s && sqlite3_step(m_s) == SQLITE_ROW; }
            bool run() { return m_s && sqlite3_step(m_s) == SQLITE_DONE; }

            // reuse a prepared statement with new values
            void reset()
            {
                if (m_s)
                {
                    sqlite3_reset(m_s);
                    sqlite3_clear_bindings(m_s);
                }
            }

            std::string text(int col) const
            {
                const unsigned char *t = sqlite3_column_text(m_s, col);
                return t ? std::string(reinterpret_cast<const char *>(t), size_t(sqlite3_column_bytes(m_s, col))) : std::string();
            }
            int64_t int64(int col) const { return sqlite3_column_int64(m_s, col); }
            int int32(int col) const { return sqlite3_column_int(m_s, col); }
            bool isNull(int col) const { return sqlite3_column_type(m_s, col) == SQLITE_NULL; }

        private:
            void bindOne(int i, const Value &v)
            {
                if (std::holds_alternative<int64_t>(v))
                {
                    sqlite3_bind_int64(m_s, i, std::get<int64_t>(v));
                }
                else if (std::holds_alternative<double>(v))
                {
                    sqlite3_bind_double(m_s, i, std::get<double>(v));
                }
                else if (std::holds_alternative<std::string>(v))
                {
                    bindOne(i, std::get<std::string>(v));
                }
                else
                {
                    sqlite3_bind_null(m_s, i);
                }
            }
            void bindOne(int i, const std::string &s) { sqlite3_bind_text(m_s, i, s.data(), int(s.size()), SQLITE_TRANSIENT); }
            void bindOne(int i, const char *s) { sqlite3_bind_text(m_s, i, s, -1, SQLITE_TRANSIENT); }
            void bindOne(int i, int64_t v) { sqlite3_bind_int64(m_s, i, v); }
            void bindOne(int i, int v) { sqlite3_bind_int64(m_s, i, v); }
            sqlite3 *m_db;
            sqlite3_stmt *m_s = nullptr;
    };

    // BEGIN … COMMIT; rolled back when it is not committed (early return, exception) or the commit fails
    class Transaction
    {
        public:
            explicit Transaction(sqlite3 *db): m_db(db) { m_open = sqlite3_exec(db, "BEGIN", nullptr, nullptr, nullptr) == SQLITE_OK; }
            ~Transaction()
            {
                if (m_open)
                {
                    sqlite3_exec(m_db, "ROLLBACK", nullptr, nullptr, nullptr);
                }
            }
            Transaction(const Transaction &) = delete;
            Transaction &operator=(const Transaction &) = delete;
            bool open() const { return m_open; }
            bool commit()
            {
                if (!m_open)
                {
                    return false;
                }
                if (sqlite3_exec(m_db, "COMMIT", nullptr, nullptr, nullptr) == SQLITE_OK)
                {
                    m_open = false;
                    return true;
                }
                log::warn("db", std::string("commit failed: ") + sqlite3_errmsg(m_db));
                return false; // the destructor rolls back
            }

        private:
            sqlite3 *m_db;
            bool m_open = false;
    };
}
