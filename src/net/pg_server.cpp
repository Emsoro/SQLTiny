// PostgreSQL v3 线协议服务端
// 覆盖:Startup / SSLRequest / 认证 / ParameterStatus / BackendKeyData /
//       Simple Query / Extended Query(Parse/Bind/Describe/Execute/Sync/Close/Flush) /
//       Terminate / 事务状态(ReadyForQuery I/T/E) / 基础 PG 兼容语句与函数改写
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#endif

#include "net/pg_server.h"
#include "net/pg_proto.h"
#include "core/session.h"
#include "parser/parser.h"
#include "parser/lexer.h"
#include "executor/executor.h"
#include <fmt/format.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#else
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <cerrno>
#endif

namespace sqltiny::net {

namespace {

using namespace sqltiny::types;

// ============================================================
// 小工具
// ============================================================

bool ascii_iequals(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) return false;
    }
    return true;
}

std::string upper_copy(std::string s) {
    for (char& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

std::string lower_copy(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string trim_copy(const std::string& s) {
    size_t b = 0, e = s.size();
    while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return s.substr(b, e - b);
}

std::string hex_dump(const uint8_t* p, size_t n) {
    std::string out = fmt::format("[{} bytes] ", n);
    size_t k = std::min<size_t>(n, 160);
    char tmp[8];
    for (size_t i = 0; i < k; ++i) {
        std::snprintf(tmp, sizeof(tmp), "%02x", p[i]);
        out += tmp;
        if (i % 32 == 31) out += ' ';
    }
    if (n > k) out += fmt::format("...(+{} more)", n - k);
    return out;
}

// ============================================================
// SQL 字面量 / 参数编码
// ============================================================

/// 生成 SQLTiny lexer 可正确还原的字符串字面量:
/// 单引号用 '' 转义,反斜杠用 \\ 转义(SQLTiny 单引号字符串按 MySQL 规则处理反斜杠)
std::string pg_quote_literal(const std::string& raw) {
    std::string out;
    out.reserve(raw.size() + 2);
    out.push_back('\'');
    for (unsigned char c : raw) {
        if (c == '\'') out += "''";
        else if (c == '\\') out += "\\\\";
        else if (c == 0) continue;
        else out.push_back(static_cast<char>(c));
    }
    out.push_back('\'');
    return out;
}

bool is_numeric_oid(uint32_t oid) {
    return oid == pg::OID_INT2 || oid == pg::OID_INT4 || oid == pg::OID_INT8 ||
           oid == pg::OID_OID || oid == pg::OID_FLOAT4 || oid == pg::OID_FLOAT8 ||
           oid == pg::OID_NUMERIC;
}

bool looks_numeric(const std::string& s) {
    if (s.empty()) return false;
    size_t i = 0;
    if (s[i] == '+' || s[i] == '-') ++i;
    bool digits = false, dot = false;
    for (; i < s.size(); ++i) {
        char c = s[i];
        if (std::isdigit(static_cast<unsigned char>(c))) { digits = true; continue; }
        if (c == '.' && !dot) { dot = true; continue; }
        if ((c == 'e' || c == 'E') && digits) {
            ++i;
            if (i < s.size() && (s[i] == '+' || s[i] == '-')) ++i;
            bool exp_digits = false;
            for (; i < s.size(); ++i) {
                if (!std::isdigit(static_cast<unsigned char>(s[i]))) return false;
                exp_digits = true;
            }
            return exp_digits;
        }
        return false;
    }
    return digits;
}

/// text 格式参数 -> SQL 字面量
std::string text_param_to_literal(const std::string& text, uint32_t oid) {
    if (oid == pg::OID_BOOL) {
        std::string lo = lower_copy(text);
        if (lo == "t" || lo == "true" || lo == "1" || lo == "y" || lo == "yes" || lo == "on")
            return "1";
        if (lo == "f" || lo == "false" || lo == "0" || lo == "n" || lo == "no" || lo == "off")
            return "0";
        return pg_quote_literal(text);
    }
    if (is_numeric_oid(oid) || oid == 0 || oid == pg::OID_UNKNOWN) {
        if (looks_numeric(text)) return text;
    }
    return pg_quote_literal(text);
}

std::string format_pg_time_us(int64_t us, bool with_date, int64_t days_since_2000) {
    int64_t sec = us / 1000000;
    int64_t frac = us % 1000000;
    if (sec < 0) { sec += 86400; frac += 1000000; }
    int hh = static_cast<int>(sec / 3600) % 24;
    int mm = static_cast<int>((sec % 3600) / 60);
    int ss = static_cast<int>(sec % 60);
    std::string out;
    if (with_date) {
        int y = 0; unsigned m = 0, d = 0;
        pg::civil_from_days(days_since_2000 + pg::PG_EPOCH_DAYS_FROM_UNIX, y, m, d);
        out = fmt::format("{:04d}-{:02d}-{:02d} {:02d}:{:02d}:{:02d}", y, m, d, hh, mm, ss);
    } else {
        out = fmt::format("{:02d}:{:02d}:{:02d}", hh, mm, ss);
    }
    if (frac) out += fmt::format(".{:06d}", frac);
    return out;
}

/// binary 格式参数 -> SQL 字面量;失败返回 false 并填 err
bool binary_param_to_literal(const uint8_t* p, size_t n, uint32_t oid,
                             std::string& out, std::string& err) {
    auto bad_len = [&]() {
        err = fmt::format("invalid binary parameter length {} for type OID {}", n, oid);
        return false;
    };
    switch (oid) {
        case pg::OID_BOOL:
            if (n != 1) return bad_len();
            out = p[0] ? "1" : "0";
            return true;
        case pg::OID_INT2:
            if (n != 2) return bad_len();
            out = std::to_string(pg::rd_i16(p));
            return true;
        case pg::OID_INT4:
        case pg::OID_OID:
            if (n != 4) return bad_len();
            out = std::to_string(pg::rd_i32(p));
            return true;
        case pg::OID_INT8:
            if (n != 8) return bad_len();
            out = std::to_string(pg::rd_i64(p));
            return true;
        case pg::OID_FLOAT4: {
            if (n != 4) return bad_len();
            uint32_t bits = pg::rd_u32(p);
            float f = 0;
            std::memcpy(&f, &bits, 4);
            if (std::isnan(f) || std::isinf(f)) { err = "NaN/Infinity parameter not supported"; return false; }
            out = fmt::format("{}", static_cast<double>(f));
            return true;
        }
        case pg::OID_FLOAT8: {
            if (n != 8) return bad_len();
            uint64_t bits = (static_cast<uint64_t>(pg::rd_u32(p)) << 32) | pg::rd_u32(p + 4);
            double d = 0;
            std::memcpy(&d, &bits, 8);
            if (std::isnan(d) || std::isinf(d)) { err = "NaN/Infinity parameter not supported"; return false; }
            out = fmt::format("{}", d);
            return true;
        }
        case pg::OID_TEXT:
        case pg::OID_VARCHAR:
        case pg::OID_BPCHAR:
        case pg::OID_JSON:
        case pg::OID_JSONB:
        case pg::OID_UNKNOWN:
        case 0: {
            std::string s(reinterpret_cast<const char*>(p), n);
            out = pg_quote_literal(s);
            return true;
        }
        case pg::OID_BYTEA: {
            std::string s(reinterpret_cast<const char*>(p), n);
            out = pg_quote_literal(s);
            return true;
        }
        case pg::OID_DATE: {
            if (n != 4) return bad_len();
            int64_t days = pg::rd_i32(p);
            int y = 0; unsigned m = 0, d = 0;
            pg::civil_from_days(days + pg::PG_EPOCH_DAYS_FROM_UNIX, y, m, d);
            out = pg_quote_literal(fmt::format("{:04d}-{:02d}-{:02d}", y, m, d));
            return true;
        }
        case pg::OID_TIME: {
            if (n != 8) return bad_len();
            out = pg_quote_literal(format_pg_time_us(pg::rd_i64(p), false, 0));
            return true;
        }
        case pg::OID_TIMESTAMP:
        case pg::OID_TIMESTAMPTZ: {
            if (n != 8) return bad_len();
            int64_t us = pg::rd_i64(p);
            int64_t days = us / (86400LL * 1000000LL);
            int64_t rem = us % (86400LL * 1000000LL);
            if (rem < 0) { rem += 86400LL * 1000000LL; --days; }
            out = pg_quote_literal(format_pg_time_us(rem, true, days));
            return true;
        }
        case pg::OID_NUMERIC:
            err = "binary numeric parameters are not supported by SQLTiny PostgreSQL protocol";
            return false;
        default:
            err = fmt::format("binary parameter type OID {} is not supported", oid);
            return false;
    }
}

/// 把 SQL 中的 $1..$n 占位符替换为 literals(越界/缺失替换为 NULL)
std::string bind_pg_sql(const std::string& sql, const std::vector<std::string>& literals) {
    std::string out;
    out.reserve(sql.size() + 32);
    size_t i = 0;
    const size_t n = sql.size();
    while (i < n) {
        char c = sql[i];
        // 单引号字符串(含 E'...' 与 '' / 反斜杠转义)
        if (c == '\'') {
            out.push_back(c); ++i;
            while (i < n) {
                char q = sql[i];
                out.push_back(q);
                if (q == '\\' && i + 1 < n) { out.push_back(sql[i + 1]); i += 2; continue; }
                ++i;
                if (q == '\'') {
                    if (i < n && sql[i] == '\'') { out.push_back('\''); ++i; continue; }
                    break;
                }
            }
            continue;
        }
        if (c == '"' || c == '`') {
            char quote = c;
            out.push_back(c); ++i;
            while (i < n) {
                char q = sql[i];
                out.push_back(q); ++i;
                if (q == quote) {
                    if (i < n && sql[i] == quote) { out.push_back(quote); ++i; continue; }
                    break;
                }
            }
            continue;
        }
        if (c == '-' && i + 1 < n && sql[i + 1] == '-') {
            while (i < n && sql[i] != '\n') out.push_back(sql[i++]);
            continue;
        }
        if (c == '/' && i + 1 < n && sql[i + 1] == '*') {
            out += "/*"; i += 2;
            while (i < n) {
                if (sql[i] == '*' && i + 1 < n && sql[i + 1] == '/') { out += "*/"; i += 2; break; }
                out.push_back(sql[i++]);
            }
            continue;
        }
        // dollar-quoted string
        if (c == '$') {
            size_t j = i + 1;
            while (j < n && (std::isalnum(static_cast<unsigned char>(sql[j])) || sql[j] == '_')) ++j;
            if (j < n && sql[j] == '$' && (j == i + 1 || !std::isdigit(static_cast<unsigned char>(sql[i + 1])))) {
                std::string tag = sql.substr(i, j - i + 1);
                out += tag;
                i = j + 1;
                size_t end = sql.find(tag, i);
                if (end == std::string::npos) { out.append(sql, i, n - i); i = n; }
                else { out.append(sql, i, end - i + tag.size()); i = end + tag.size(); }
                continue;
            }
            if (j > i + 1 && std::isdigit(static_cast<unsigned char>(sql[i + 1]))) {
                size_t idx = 0;
                for (size_t k = i + 1; k < j; ++k) idx = idx * 10 + static_cast<size_t>(sql[k] - '0');
                if (idx >= 1 && idx <= literals.size()) out += literals[idx - 1];
                else out += "NULL";
                i = j;
                continue;
            }
        }
        out.push_back(c);
        ++i;
    }
    return out;
}

size_t max_dollar_placeholder(const std::string& sql) {
    size_t mx = 0;
    size_t i = 0, n = sql.size();
    while (i < n) {
        char c = sql[i];
        if (c == '\'') {
            ++i;
            while (i < n) {
                if (sql[i] == '\\' && i + 1 < n) { i += 2; continue; }
                if (sql[i] == '\'') { ++i; if (i < n && sql[i] == '\'') { ++i; continue; } break; }
                ++i;
            }
            continue;
        }
        if (c == '"' || c == '`') {
            char q = c; ++i;
            while (i < n) { if (sql[i] == q) { ++i; if (i < n && sql[i] == q) { ++i; continue; } break; } ++i; }
            continue;
        }
        if (c == '$' && i + 1 < n && std::isdigit(static_cast<unsigned char>(sql[i + 1]))) {
            size_t j = i + 1, idx = 0;
            while (j < n && std::isdigit(static_cast<unsigned char>(sql[j]))) {
                idx = idx * 10 + static_cast<size_t>(sql[j] - '0');
                ++j;
            }
            mx = std::max(mx, idx);
            i = j;
            continue;
        }
        ++i;
    }
    return mx;
}

// ============================================================
// SQL 拆分 / 分类 / 改写
// ============================================================

std::vector<std::string> split_statements(const std::string& sql) {
    std::vector<std::string> out;
    size_t start = 0;
    char quote = 0;
    bool line_comment = false, block_comment = false;
    std::string dollar_tag;
    size_t i = 0;
    while (i < sql.size()) {
        char c = sql[i];
        if (line_comment) { if (c == '\n') line_comment = false; ++i; continue; }
        if (block_comment) {
            if (c == '*' && i + 1 < sql.size() && sql[i + 1] == '/') { block_comment = false; i += 2; }
            else ++i;
            continue;
        }
        if (!dollar_tag.empty()) {
            if (sql.compare(i, dollar_tag.size(), dollar_tag) == 0) { i += dollar_tag.size(); dollar_tag.clear(); }
            else ++i;
            continue;
        }
        if (quote) {
            if (quote == '\'' && c == '\\' && i + 1 < sql.size()) { i += 2; continue; }
            if (c == quote) {
                if (i + 1 < sql.size() && sql[i + 1] == quote) { i += 2; continue; }
                quote = 0;
            }
            ++i;
            continue;
        }
        if (c == '\'' || c == '"' || c == '`') { quote = c; ++i; continue; }
        if (c == '-' && i + 1 < sql.size() && sql[i + 1] == '-') { line_comment = true; i += 2; continue; }
        if (c == '#') { line_comment = true; ++i; continue; }
        if (c == '/' && i + 1 < sql.size() && sql[i + 1] == '*') { block_comment = true; i += 2; continue; }
        if (c == '$') {
            size_t j = i + 1;
            while (j < sql.size() && (std::isalnum(static_cast<unsigned char>(sql[j])) || sql[j] == '_')) ++j;
            if (j < sql.size() && sql[j] == '$' && (j == i + 1 || !std::isdigit(static_cast<unsigned char>(sql[i + 1])))) {
                dollar_tag = sql.substr(i, j - i + 1);
                i = j + 1;
                continue;
            }
        }
        if (c == ';') {
            std::string stmt = trim_copy(sql.substr(start, i - start));
            if (!stmt.empty()) out.push_back(stmt);
            start = i + 1;
            ++i;
            continue;
        }
        ++i;
    }
    std::string tail = trim_copy(sql.substr(start));
    if (!tail.empty()) out.push_back(tail);
    return out;
}

enum class SqlClass {
    Empty, Select, Insert, Update, Delete, CreateTable, DropTable, CreateDatabase,
    DropDatabase, CreateIndex, CreateView, AlterTable, Truncate, Show, Set, Begin,
    Commit, Rollback, Savepoint, Release, Use, Explain, Other
};

SqlClass classify_sql(const std::string& sql) {
    parser::Lexer lx(sql);
    parser::Token t1;
    do { t1 = lx.next(); } while (t1.kind == parser::TokenKind::Semi);
    using TK = parser::TokenKind;
    if (t1.kind == TK::Eof) return SqlClass::Empty;
    switch (t1.kind) {
        case TK::KwSelect: case TK::KwWith: return SqlClass::Select;
        case TK::KwInsert: return SqlClass::Insert;
        case TK::KwUpdate: return SqlClass::Update;
        case TK::KwDelete: return SqlClass::Delete;
        case TK::KwTruncate: return SqlClass::Truncate;
        case TK::KwAlter: return SqlClass::AlterTable;
        case TK::KwShow: return SqlClass::Show;
        case TK::KwSet: return SqlClass::Set;
        case TK::KwBegin: case TK::KwStart: return SqlClass::Begin;
        case TK::KwCommit: case TK::KwEnd: return SqlClass::Commit;
        case TK::KwRollback: return SqlClass::Rollback;
        case TK::KwSavepoint: return SqlClass::Savepoint;
        case TK::KwRelease: return SqlClass::Release;
        case TK::KwUse: return SqlClass::Use;
        case TK::KwExplain: return SqlClass::Explain;
        case TK::KwCreate: {
            auto t2 = lx.next();
            if (t2.kind == TK::KwTable) return SqlClass::CreateTable;
            if (t2.kind == TK::KwDatabase || t2.kind == TK::KwSchema) return SqlClass::CreateDatabase;
            if (t2.kind == TK::KwIndex || t2.kind == TK::KwUnique) return SqlClass::CreateIndex;
            if (t2.kind == TK::KwView) return SqlClass::CreateView;
            return SqlClass::Other;
        }
        case TK::KwDrop: {
            auto t2 = lx.next();
            if (t2.kind == TK::KwTable) return SqlClass::DropTable;
            if (t2.kind == TK::KwDatabase || t2.kind == TK::KwSchema) return SqlClass::DropDatabase;
            if (t2.kind == TK::KwIndex) return SqlClass::CreateIndex;
            if (t2.kind == TK::KwView) return SqlClass::CreateView;
            return SqlClass::Other;
        }
        default: {
            std::string w = upper_copy(t1.text);
            if (w == "RESET") return SqlClass::Set;
            return SqlClass::Other;
        }
    }
}

std::string leading_word_upper(const std::string& sql) {
    parser::Lexer lx(sql);
    auto t = lx.next();
    while (t.kind == parser::TokenKind::Semi) t = lx.next();
    if (t.kind == parser::TokenKind::Eof) return "";
    return upper_copy(t.text);
}

bool second_word_is_to(const std::string& sql) {
    parser::Lexer lx(sql);
    auto t1 = lx.next();
    while (t1.kind == parser::TokenKind::Semi) t1 = lx.next();
    if (t1.kind == parser::TokenKind::Eof) return false;
    auto t2 = lx.next();
    return t2.kind == parser::TokenKind::KwTo ||
           (t2.kind == parser::TokenKind::Ident && ascii_iequals(t2.text, "to"));
}

bool sql_has_word(const std::string& sql, const std::string& word) {
    parser::Lexer lx(sql);
    while (true) {
        auto t = lx.next();
        if (t.kind == parser::TokenKind::Eof) return false;
        if (ascii_iequals(t.text, word)) return true;
    }
}

/// 去掉 PG 的 pg_catalog. / "pg_catalog". 限定前缀(引号外)
std::string strip_pg_catalog(const std::string& sql) {
    std::string out;
    out.reserve(sql.size());
    size_t i = 0, n = sql.size();
    char quote = 0;
    bool line_comment = false, block_comment = false;
    while (i < n) {
        char c = sql[i];
        if (line_comment) { out.push_back(c); if (c == '\n') line_comment = false; ++i; continue; }
        if (block_comment) {
            out.push_back(c);
            if (c == '*' && i + 1 < n && sql[i + 1] == '/') { out.push_back('/'); i += 2; block_comment = false; }
            else ++i;
            continue;
        }
        if (quote) {
            out.push_back(c);
            if (quote == '\'' && c == '\\' && i + 1 < n) { out.push_back(sql[i + 1]); i += 2; continue; }
            if (c == quote) {
                if (i + 1 < n && sql[i + 1] == quote) { out.push_back(quote); i += 2; continue; }
                quote = 0;
            }
            ++i;
            continue;
        }
        if (c == '\'' || c == '"' || c == '`') { quote = c; out.push_back(c); ++i; continue; }
        if (c == '-' && i + 1 < n && sql[i + 1] == '-') { line_comment = true; out += "--"; i += 2; continue; }
        if (c == '/' && i + 1 < n && sql[i + 1] == '*') { block_comment = true; out += "/*"; i += 2; continue; }
        bool prev_ident = i > 0 && (std::isalnum(static_cast<unsigned char>(sql[i - 1])) || sql[i - 1] == '_');
        if (!prev_ident && i + 11 <= n &&
            ascii_iequals(std::string_view(sql.data() + i, 11), "pg_catalog.")) {
            i += 11;
            continue;
        }
        if (!prev_ident && i + 13 <= n && sql[i] == '"' &&
            ascii_iequals(std::string_view(sql.data() + i + 1, 10), "pg_catalog") &&
            sql[i + 11] == '"' && sql[i + 12] == '.') {
            i += 13;
            continue;
        }
        out.push_back(c);
        ++i;
    }
    return out;
}

/// PG 事务语句 / 标识符前缀归一化
std::string normalize_pg_sql(const std::string& raw) {
    std::string sql = strip_pg_catalog(raw);
    parser::Lexer lx(sql);
    std::vector<parser::Token> toks;
    while (true) {
        auto t = lx.next();
        if (t.kind == parser::TokenKind::Eof) break;
        toks.push_back(std::move(t));
    }
    while (!toks.empty() && toks.back().kind == parser::TokenKind::Semi) toks.pop_back();
    if (toks.empty()) return "";
    using TK = parser::TokenKind;

    if (toks[0].kind == TK::KwBegin) {
        std::vector<std::string> rest;
        for (size_t k = 1; k < toks.size(); ++k) rest.push_back(upper_copy(toks[k].text));
        bool trivial = rest.empty() ||
                       (rest.size() == 1 && (rest[0] == "WORK" || rest[0] == "TRANSACTION"));
        if (trivial) return "BEGIN";
        for (size_t k = 0; k + 1 < rest.size(); ++k) {
            if (rest[k] == "ISOLATION" && rest[k + 1] == "LEVEL") {
                std::string lvl;
                if (k + 2 < rest.size()) {
                    if (rest[k + 2] == "READ" && k + 3 < rest.size() &&
                        (rest[k + 3] == "COMMITTED" || rest[k + 3] == "UNCOMMITTED")) {
                        lvl = "READ " + rest[k + 3];
                    } else if (rest[k + 2] == "REPEATABLE" && k + 3 < rest.size() &&
                               rest[k + 3] == "READ") {
                        lvl = "REPEATABLE READ";
                    } else if (rest[k + 2] == "SERIALIZABLE") {
                        lvl = "SERIALIZABLE";
                    }
                }
                if (!lvl.empty()) return "START TRANSACTION ISOLATION LEVEL " + lvl;
                break;
            }
        }
        return "BEGIN";
    }
    if (toks[0].kind == TK::KwCommit || toks[0].kind == TK::KwEnd) return "COMMIT";
    if (toks[0].kind == TK::KwRollback) {
        if (toks.size() >= 2 && toks[1].kind == TK::KwTo) return sql;
        return "ROLLBACK";
    }
    if (toks[0].kind == TK::Ident) {
        std::string w = upper_copy(toks[0].text);
        if (w == "ABORT") return "ROLLBACK";
        if (w == "END") return "COMMIT";
    }
    return sql;
}

std::string tag_for(SqlClass cls, const executor::ResultSet& rs) {
    switch (cls) {
        case SqlClass::Select:         return fmt::format("SELECT {}", rs.rows.size());
        case SqlClass::Insert:         return fmt::format("INSERT 0 {}", rs.affected_rows);
        case SqlClass::Update:         return fmt::format("UPDATE {}", rs.affected_rows);
        case SqlClass::Delete:         return fmt::format("DELETE {}", rs.affected_rows);
        case SqlClass::CreateTable:    return "CREATE TABLE";
        case SqlClass::DropTable:      return "DROP TABLE";
        case SqlClass::CreateDatabase: return "CREATE DATABASE";
        case SqlClass::DropDatabase:   return "DROP DATABASE";
        case SqlClass::CreateIndex:    return "CREATE INDEX";
        case SqlClass::CreateView:     return "CREATE VIEW";
        case SqlClass::AlterTable:     return "ALTER TABLE";
        case SqlClass::Truncate:       return "TRUNCATE TABLE";
        case SqlClass::Show:           return "SHOW";
        case SqlClass::Set:            return "SET";
        case SqlClass::Begin:          return "BEGIN";
        case SqlClass::Commit:         return "COMMIT";
        case SqlClass::Rollback:       return "ROLLBACK";
        case SqlClass::Savepoint:      return "SAVEPOINT";
        case SqlClass::Release:        return "RELEASE";
        case SqlClass::Use:            return "SET";
        case SqlClass::Explain:        return "EXPLAIN";
        default:                       return "OK";
    }
}

std::string pg_sqlstate_from(const executor::ResultSet& rs) {
    switch (rs.mysql_errno) {
        case 1062: return "23505";   // duplicate key -> unique_violation
        case 1048:
        case 1364: return "23502";   // not null violation
        case 1451:
        case 1452: return "23503";   // foreign key violation
        case 1146: return "42P01";   // undefined_table
        case 1054: return "42703";   // undefined_column
        case 1049: return "3D000";   // invalid_catalog_name
        case 1064: return "42601";   // syntax_error
        case 1060: return "42701";   // duplicate_column
        case 1050: return "42P07";   // duplicate_table
        case 1007: return "42P04";   // duplicate_database
        case 1406: return "22001";   // string_data_right_truncation
        case 1264: return "22003";   // numeric_value_out_of_range
        case 1292: return "22P02";   // invalid_text_representation
        case 1213: return "40001";   // serialization_failure
        case 1044: return "42501";   // insufficient_privilege
        default: break;
    }
    if (rs.sql_state.size() == 5) return rs.sql_state;
    return "XX000";
}

// ============================================================
// 消息读取辅助
// ============================================================

struct MsgReader {
    const uint8_t* p;
    size_t n;
    size_t pos = 0;
    bool ok = true;

    MsgReader(const uint8_t* d, size_t len) : p(d), n(len) {}

    bool eof() const { return pos >= n; }
    uint8_t u8() {
        if (pos + 1 > n) { ok = false; return 0; }
        return p[pos++];
    }
    int16_t i16() {
        if (pos + 2 > n) { ok = false; return 0; }
        int16_t v = pg::rd_i16(p + pos);
        pos += 2;
        return v;
    }
    int32_t i32() {
        if (pos + 4 > n) { ok = false; return 0; }
        int32_t v = pg::rd_i32(p + pos);
        pos += 4;
        return v;
    }
    std::string cstr() {
        size_t start = pos;
        while (pos < n && p[pos] != 0) ++pos;
        if (pos >= n) { ok = false; return {}; }
        std::string s(reinterpret_cast<const char*>(p + start), pos - start);
        ++pos;
        return s;
    }
    bool bytes(size_t len, std::string& out) {
        if (pos + len > n) { ok = false; return false; }
        out.assign(reinterpret_cast<const char*>(p + pos), len);
        pos += len;
        return true;
    }
};

struct ExecOutcome {
    bool ok = true;
    bool empty_query = false;
    std::string sqlstate;
    std::string message;
    std::string tag;
    std::vector<std::string> columns;
    std::vector<SqlType> col_types;
    std::vector<uint32_t> col_oids;  // 可选:按列覆盖 PG 类型 OID(数组列等)
    std::vector<storage::Row> rows;
};

struct PreparedStmt {
    std::string sql;
    std::vector<uint32_t> param_oids;
    size_t param_count = 0;
};

struct Portal {
    std::string stmt_name;
    std::string bound_sql;
    std::vector<int16_t> result_formats;
    bool fields_resolved = false;
    std::vector<pg::FieldDesc> fields;
    std::vector<SqlType> col_types;
    std::vector<uint32_t> col_oids;
    bool prefetched = false;
    ExecOutcome prefetch;
    bool executed = false;
    bool done = false;
    bool has_rows = false;
    size_t cursor = 0;
    std::string tag;
};

int16_t result_format_for(const std::vector<int16_t>& fmts, size_t i) {
    if (fmts.empty()) return 0;
    if (fmts.size() == 1) return fmts[0];
    return i < fmts.size() ? fmts[i] : 0;
}

std::vector<pg::FieldDesc> build_fields(const std::vector<std::string>& columns,
                                        const std::vector<SqlType>& col_types,
                                        const std::vector<int16_t>& resfmts,
                                        const std::vector<uint32_t>& col_oids = {}) {
    std::vector<pg::FieldDesc> fields;
    fields.reserve(columns.size());
    for (size_t i = 0; i < columns.size(); ++i) {
        SqlType t = i < col_types.size() ? col_types[i] : SqlType::Varchar;
        uint32_t oid = (i < col_oids.size() && col_oids[i] != 0)
            ? col_oids[i] : pg::oid_for_type(t);
        int16_t fmt = result_format_for(resfmts, i);
        if (fmt == 1 && !pg::oid_supports_binary(oid)) fmt = 0;
        pg::FieldDesc f;
        f.name = columns[i];
        f.type_oid = oid;
        f.type_size = pg::typlen_for_oid(oid);
        f.type_modifier = -1;
        f.format = fmt;
        fields.push_back(std::move(f));
    }
    return fields;
}

// ============================================================
// 单连接处理
// ============================================================

class PgConnection {
public:
    PgConnection(int fd, const ServerConfig& cfg, uint32_t tid, uint16_t listen_port)
        : fd_(fd), cfg_(cfg), tid_(tid), listen_port_(listen_port) {}

    void run() {
        if (!startup()) return;
        command_loop();
    }

private:
    int fd_;
    ServerConfig cfg_;
    uint32_t tid_;
    uint16_t listen_port_;
    core::Session session_;
    bool txn_failed_ = false;
    bool skip_until_sync_ = false;
    bool closing_ = false;
    std::unordered_map<std::string, PreparedStmt> statements_;
    std::unordered_map<std::string, Portal> portals_;

    void dbg(const std::string& line) {
        if (cfg_.query_log.empty()) return;
        static std::mutex mu;
        std::lock_guard<std::mutex> lk(mu);
        if (FILE* f = std::fopen(cfg_.query_log.c_str(), "a")) {
            std::fputs(line.c_str(), f);
            std::fclose(f);
        }
    }

    char txn_status() const {
        if (txn_failed_) return 'E';
        if (session_.isInTransaction()) return 'T';
        return 'I';
    }

    bool send(const std::vector<uint8_t>& msg) {
        return pg::send_message(fd_, msg);
    }

    bool send_error(const std::string& state, const std::string& message,
                    const std::string& detail = "") {
        dbg(fmt::format("[PG SEND] ErrorResponse state={} msg={}\n", state, message));
        return send(pg::msg_error_response(state, message, detail));
    }

    bool send_outcome_error(const ExecOutcome& out) {
        return send_error(out.sqlstate.empty() ? "XX000" : out.sqlstate, out.message);
    }

    bool send_ready() {
        return send(pg::msg_ready_for_query(txn_status()));
    }

    /// 扩展协议错误:发送 ErrorResponse 后忽略后续消息直到 Sync
    bool send_extended_error(const std::string& state, const std::string& message) {
        skip_until_sync_ = true;
        if (session_.isInTransaction()) txn_failed_ = true;
        return send_error(state, message);
    }

    // ---------------- 启动阶段 ----------------

    bool startup() {
        std::map<std::string, std::string> params;
        std::vector<uint8_t> body;
        while (true) {
            if (!pg::recv_startup(fd_, body)) {
                dbg("[PG FAIL] read startup packet (EOF/reset)\n");
                return false;
            }
            if (body.size() < 4) return false;
            int32_t code = pg::rd_i32(body.data());
            dbg(fmt::format("[PG RECV] startup code={} {}\n", code, hex_dump(body.data(), body.size())));

            if (code == pg::SSL_REQUEST_CODE || code == pg::GSSENC_REQUEST_CODE) {
                // 不支持 TLS / GSSAPI:按协议回单字节 'N',客户端继续发 StartupMessage
                uint8_t no = 'N';
                if (!send_all(fd_, &no, 1)) return false;
                dbg("[PG SEND] 'N' (SSL/GSSENC unsupported)\n");
                continue;
            }
            if (code == pg::CANCEL_REQUEST_CODE) {
                // 取消请求:无响应,直接关闭连接
                dbg("[PG RECV] CancelRequest -> close\n");
                return false;
            }
            if ((code >> 16) != 3) {
                int major = code >> 16, minor = code & 0xffff;
                send_error("0A000", fmt::format("unsupported frontend protocol {}.{}: server supports 3.0", major, minor));
                return false;
            }
            if (code != pg::PROTOCOL_VERSION_3_0) {
                // 3.x 小版本:兼容处理(目前只有 3.0)
            }

            // 解析 key\0value\0 ... \0
            size_t pos = 4;
            while (pos < body.size()) {
                size_t ks = pos;
                while (pos < body.size() && body[pos] != 0) ++pos;
                if (pos >= body.size()) break;
                std::string key(reinterpret_cast<const char*>(body.data() + ks), pos - ks);
                ++pos;
                if (key.empty()) break;
                size_t vs = pos;
                while (pos < body.size() && body[pos] != 0) ++pos;
                if (pos >= body.size()) break;
                std::string val(reinterpret_cast<const char*>(body.data() + vs), pos - vs);
                ++pos;
                params[key] = val;
            }
            break;
        }

        std::string user = params.count("user") ? params["user"] : "";
        std::string database = params.count("database") ? params["database"] : "";
        std::string app_name = params.count("application_name") ? params["application_name"] : "";
        dbg(fmt::format("[PG HANDSHAKE] tid={} user='{}' database='{}' app='{}' params={}\n",
                        tid_, user, database, app_name, params.size()));

        // 用户校验(开发期与 MySQL 协议一致:只允许配置的用户名)。
        // 兼容 PG 生态默认超级用户 'postgres'(psql/DBX/DBeaver 等常作为缺省 user),
        // 将其作为配置用户的别名,认证身份统一到 cfg_.user。
        std::string effective_user = user;
        if (!cfg_.user.empty() && user != cfg_.user) {
            if (user == "postgres") {
                effective_user = cfg_.user;
                dbg(fmt::format("[PG HANDSHAKE] role 'postgres' aliased to '{}'\n", cfg_.user));
            } else {
                send_error("28000", fmt::format("role \"{}\" does not exist", user));
                return false;
            }
        }

        // 数据库校验:显式指定不存在的库拒绝;以下 PG 客户端缺省库回落到 default:
        //   - dbname = user(与用户名同名,psql/psycopg 未指定库时的默认)
        //   - dbname = postgres / template1(PG 生态默认库,DBX/DBeaver 等常用)
        auto& cat = core::Database::instance().catalog();
        if (!database.empty() && !cat.database_exists(database)) {
            if (database == effective_user || database == user ||
                database == "postgres" || database == "template1") {
                dbg(fmt::format("[PG HANDSHAKE] database '{}' not found, fallback to 'default'\n", database));
                database = "default";
            } else {
                send_error("3D000", fmt::format("database \"{}\" does not exist", database));
                return false;
            }
        }

        // 密码认证:未配置密码时信任认证;配置了密码则要求 cleartext password
        if (!cfg_.password.empty()) {
            if (!send(pg::msg_auth_cleartext_password())) return false;
            uint8_t mtype = 0;
            std::vector<uint8_t> mbody;
            if (!pg::recv_message(fd_, mtype, mbody) || mtype != 'p') {
                send_error("08P01", "expected password response");
                return false;
            }
            MsgReader r(mbody.data(), mbody.size());
            std::string pwd = r.cstr();
            if (pwd != cfg_.password) {
                send_error("28P01", fmt::format("password authentication failed for user \"{}\"", user));
                return false;
            }
        }

        // 认证成功
        if (!send(pg::msg_auth_ok())) return false;

        session_.pg_protocol = true;
        session_.user = effective_user;
        session_.pg_backend_pid = static_cast<int64_t>(tid_);
        session_.current_database = database.empty() ? "default" : database;
        core::pg_setting_set(session_, "application_name", app_name);
        core::pg_setting_set(session_, "server_port", std::to_string(listen_port_));
        core::pg_setting_set(session_, "session_authorization", effective_user);

        // ParameterStatus 列表
        const std::pair<const char*, std::string> statuses[] = {
            {"application_name", app_name},
            {"client_encoding", "UTF8"},
            {"DateStyle", "ISO, MDY"},
            {"default_transaction_read_only", "off"},
            {"in_hot_standby", "off"},
            {"integer_datetimes", "on"},
            {"IntervalStyle", "postgres"},
            {"is_superuser", "on"},
            {"server_encoding", "UTF8"},
            {"server_version", "14.0"},
            {"session_authorization", user},
            {"standard_conforming_strings", "off"},
            {"TimeZone", "UTC"},
            {"transaction_isolation", core::pg_setting_get(session_, "transaction_isolation")},
        };
        for (const auto& kv : statuses) {
            if (!send(pg::msg_parameter_status(kv.first, kv.second))) return false;
        }

        int32_t secret = static_cast<int32_t>(
            (static_cast<uint32_t>(std::chrono::steady_clock::now().time_since_epoch().count()) * 2654435761u) ^
            (tid_ * 40503u));
        if (!send(pg::msg_backend_key_data(static_cast<int32_t>(tid_), secret))) return false;
        if (!send_ready()) return false;
        dbg(fmt::format("[PG CONN] tid={} ready db='{}'\n", tid_, session_.current_database));
        return true;
    }

    // ---------------- SQL 执行 ----------------

    /// PG 风格 SHOW <guc>;返回 true 表示已处理(MySQL 风格 SHOW 返回 false 交给引擎)
    bool try_handle_show(const std::string& sql, ExecOutcome& out) {
        parser::Lexer lx(sql);
        std::vector<std::string> toks;
        while (true) {
            auto t = lx.next();
            if (t.kind == parser::TokenKind::Eof || t.kind == parser::TokenKind::Semi) break;
            toks.push_back(lower_copy(t.text));
        }
        if (toks.size() < 2) {
            out.ok = false; out.sqlstate = "42601";
            out.message = "syntax error at or near \"SHOW\"";
            return true;
        }
        std::string name = toks[1];
        static const std::set<std::string> mysql_shows = {
            "tables", "databases", "schemas", "columns", "fields", "create", "status",
            "variables", "table", "index", "keys", "engines", "plugins", "charset",
            "character", "collation", "processlist", "triggers", "warnings", "errors",
            "full", "global", "session",
        };
        if (mysql_shows.count(name)) return false;

        if (name == "transaction") {
            if (toks.size() >= 3 && toks[2] == "isolation") name = "transaction_isolation";
            else if (toks.size() >= 3 && toks[2] == "read") name = "transaction_read_only";
            else name = "transaction_isolation";
        } else if (name == "time" && toks.size() >= 3 && toks[2] == "zone") {
            name = "timezone";
        }

        out.ok = true;
        out.tag = "SHOW";
        if (name == "all") {
            out.columns = {"name", "setting", "description"};
            out.col_types = {SqlType::Varchar, SqlType::Varchar, SqlType::Varchar};
            static const char* names[] = {
                "server_version", "server_encoding", "client_encoding",
                "standard_conforming_strings", "DateStyle", "TimeZone",
                "integer_datetimes", "is_superuser", "session_authorization",
                "application_name", "search_path", "transaction_isolation",
                "default_transaction_isolation", "transaction_read_only",
                "max_identifier_length", "in_hot_standby", "server_port",
                "IntervalStyle", "bytea_output", "extra_float_digits",
            };
            for (const char* n : names) {
                bool found = false;
                std::string val = core::pg_setting_get(session_, n, &found);
                if (!found) continue;
                out.rows.push_back({types::Value::make_string(n),
                                    types::Value::make_string(val),
                                    types::Value::make_string("")});
            }
            return true;
        }

        bool found = false;
        std::string val = core::pg_setting_get(session_, name, &found);
        if (!found) {
            out.ok = false; out.sqlstate = "42704";
            out.message = fmt::format("unrecognized configuration parameter \"{}\"", name);
            return true;
        }
        out.columns = {name};
        out.col_types = {SqlType::Varchar};
        out.rows.push_back({types::Value::make_string(val)});
        return true;
    }

    ExecOutcome outcome_from_rs(const executor::ResultSet& rs, SqlClass cls) {
        ExecOutcome out;
        out.ok = true;
        out.columns = rs.column_names;
        out.col_types = rs.column_types;
        out.rows = rs.rows;
        out.tag = tag_for(cls, rs);
        return out;
    }

    ExecOutcome outcome_error_from_rs(const executor::ResultSet& rs) {
        ExecOutcome out;
        out.ok = false;
        out.sqlstate = pg_sqlstate_from(rs);
        out.message = rs.error_message;
        return out;
    }

    ExecOutcome execute_one(const std::string& raw_sql, bool probe = false) {
        ExecOutcome out;
        std::string sql = normalize_pg_sql(trim_copy(raw_sql));
        if (sql.empty()) {
            out.empty_query = true;
            return out;
        }
        SqlClass cls = classify_sql(sql);

        // 事务失败态(PG:错误后只能 ROLLBACK / COMMIT(等价 ROLLBACK)/ ROLLBACK TO)
        if (txn_failed_ && !probe) {
            if (cls == SqlClass::Commit) {
                auto rs = session_.execute("ROLLBACK");
                if (!rs.ok) return outcome_error_from_rs(rs);
                txn_failed_ = false;
                out.ok = true; out.tag = "ROLLBACK";
                return out;
            }
            if (cls == SqlClass::Rollback) {
                auto rs = session_.execute(sql);
                if (!rs.ok) return outcome_error_from_rs(rs);
                txn_failed_ = false;
                out.ok = true; out.tag = "ROLLBACK";
                return out;
            }
            out.ok = false;
            out.sqlstate = "25P02";
            out.message = "current transaction is aborted, commands ignored until end of transaction block";
            return out;
        }

        // PG 风格 SHOW <guc>
        if (cls == SqlClass::Show) {
            ExecOutcome show_out;
            if (try_handle_show(sql, show_out)) return show_out;
        }

        // 无需引擎执行的 PG 兼容语句
        std::string lead = leading_word_upper(sql);
        if (lead == "RESET") { out.tag = "RESET"; return out; }
        if (lead == "DISCARD") { out.tag = sql_has_word(sql, "ALL") ? "DISCARD ALL" : "DISCARD"; return out; }
        if (lead == "DEALLOCATE") { out.tag = sql_has_word(sql, "ALL") ? "DEALLOCATE ALL" : "DEALLOCATE"; return out; }
        if (lead == "VACUUM") { out.tag = "VACUUM"; return out; }
        if (lead == "ANALYZE" || lead == "ANALYSE") { out.tag = "ANALYZE"; return out; }
        if (lead == "CHECKPOINT") { out.tag = "CHECKPOINT"; return out; }
        if (lead == "LISTEN" || lead == "UNLISTEN" || lead == "NOTIFY" || lead == "LOAD") {
            out.tag = lead;
            return out;
        }
        if (lead == "CLOSE") { out.tag = "CLOSE CURSOR"; return out; }
        if (lead == "SHUTDOWN") {
            g_shutdown_requested.store(true, std::memory_order_relaxed);
            closing_ = true;
            out.tag = "SHUTDOWN";
            return out;
        }

        // tokio-postgres(DBX 底层驱动)类型解析查询拦截:
        // prepare.rs 的 get_type(oid) 对未知 OID 发 TYPEINFO_QUERY(7 列),
        // 该查询返回 0 行时驱动直接 Err(unexpected_message) -> DBX 反复重试整个
        // prepare(表现为读列/索引一直转圈)。这里对任意 OID 兜底返回一个 text 类型行,
        // 让驱动把未知 OID 当作简单类型缓存,打断循环。
        {
            std::string low = lower_copy(sql);
            bool is_typeinfo = cls == SqlClass::Select &&
                low.find("pg_type") != std::string::npos &&
                low.find("rngsubtype") != std::string::npos &&
                low.find("typrelid") != std::string::npos &&
                low.find("typbasetype") != std::string::npos;
            if (is_typeinfo) {
                out.ok = true;
                out.columns = {"typname", "typtype", "typelem", "rngsubtype",
                               "typbasetype", "nspname", "typrelid"};
                // typtype 用 bpchar(18) 使 DBX 的 row.try_get::<i8>(1) 能解析;
                // typelem/rngsubtype/typbasetype/typrelid 必须是 PG OID(26),
                // 否则 tokio-postgres 的 row.try_get::<Oid>() 严格类型检查失败 -> get_type 报错 -> 循环。
                out.col_types = {types::SqlType::Varchar, types::SqlType::Char,
                                 types::SqlType::Int, types::SqlType::Int,
                                 types::SqlType::Int, types::SqlType::Varchar,
                                 types::SqlType::Int};
                out.col_oids = {pg::OID_VARCHAR, pg::OID_CHAR, pg::OID_OID,
                                pg::OID_OID, pg::OID_OID, pg::OID_VARCHAR,
                                pg::OID_OID};
                storage::Row row;
                row.push_back(types::Value::make_string("text"));  // typname
                row.push_back(types::Value::make_string("b"));     // typtype='b' (base)
                row.push_back(types::Value::make_int(0));          // typelem
                row.push_back(types::Value::make_null());          // rngsubtype
                row.push_back(types::Value::make_int(0));          // typbasetype
                row.push_back(types::Value::make_string("pg_catalog"));  // nspname
                row.push_back(types::Value::make_int(0));          // typrelid
                out.rows.push_back(std::move(row));
                out.tag = "SELECT 1";
                return out;
            }
        }

        // 系统 catalog 表函数查询拦截(DBX 外键探测等):
        // SQLTiny 的 pg_constraint/pg_trigger 为空表,当其查询含 parser 不支持的
        // 表函数(generate_series/unnest ... WITH ORDINALITY)或数组下标时,
        // 结果必然为空。这里按 SELECT 投影别名返回列结构正确的空结果集,
        // 避免 42601 导致客户端反复重试(读列/索引转圈)。
        {
            std::string low = lower_copy(sql);
            bool catalog_empty_tbl = low.find("pg_constraint") != std::string::npos ||
                                     low.find("pg_trigger") != std::string::npos;
            bool has_pg_index = low.find("pg_index") != std::string::npos;
            bool hard_func = sql_has_word(sql, "generate_series") ||
                             (sql_has_word(sql, "unnest") &&
                              sql.find("ORDINALITY") != std::string::npos) ||
                             low.find("array_length(") != std::string::npos;
            // 索引查询(含 pg_index)由下面的专用拦截处理,这里只处理纯 FK/触发器探测
            if (cls == SqlClass::Select && catalog_empty_tbl && !has_pg_index && hard_func) {
                parser::Lexer lx(sql);
                std::vector<parser::Token> toks;
                while (true) {
                    auto t = lx.next();
                    if (t.kind == parser::TokenKind::Eof) break;
                    toks.push_back(std::move(t));
                }
                using TK = parser::TokenKind;
                size_t ti = 0;
                while (ti < toks.size() && toks[ti].kind != TK::KwSelect) ++ti;
                std::vector<std::string> aliases;
                if (ti < toks.size()) {
                    ++ti;
                    int depth = 0;
                    std::vector<parser::Token> proj;
                    for (; ti < toks.size(); ++ti) {
                        auto k = toks[ti].kind;
                        if (k == TK::LParen) { ++depth; proj.push_back(toks[ti]); continue; }
                        if (k == TK::RParen) { --depth; proj.push_back(toks[ti]); continue; }
                        if (depth == 0 && (k == TK::KwFrom || k == TK::KwWhere)) break;
                        proj.push_back(toks[ti]);
                    }
                    std::vector<std::vector<parser::Token>> items(1);
                    depth = 0;
                    for (const auto& t : proj) {
                        if (t.kind == TK::LParen) ++depth;
                        else if (t.kind == TK::RParen) --depth;
                        if (t.kind == TK::Comma && depth == 0) { items.emplace_back(); continue; }
                        items.back().push_back(t);
                    }
                    for (const auto& seg : items) {
                        int d = 0;
                        std::string name;
                        for (size_t k = 0; k + 1 < seg.size(); ++k) {
                            if (seg[k].kind == TK::LParen) { ++d; continue; }
                            if (seg[k].kind == TK::RParen) { --d; continue; }
                            if (d == 0 && seg[k].kind == TK::KwAs) name = seg[k + 1].text;
                        }
                        if (!name.empty()) aliases.push_back(name);
                    }
                }
                if (aliases.empty()) aliases = {"constraint_name"};
                out.ok = true;
                for (auto& a : aliases) {
                    out.columns.push_back(a);
                    std::string l = lower_copy(a);
                    out.col_types.push_back((l.find("raw") != std::string::npos)
                        ? types::SqlType::Varchar : types::SqlType::Varchar);
                    out.col_oids.push_back(0);
                }
                out.rows.clear();
                out.tag = "SELECT 0";
                return out;
            }
        }

        // GUI(GoNavi/DBeaver/DBX/SilKit)列举索引的元数据查询拦截:
        // 这些客户端用 parser 不支持的表函数/数组子查询,例如
        //   GoNavi:  JOIN unnest(ix.indkey) WITH ORDINALITY AS x(attnum, ordinality) ON TRUE
        //   DBeaver: JOIN LATERAL unnest(ix.indkey, ix.indclass) WITH ORDINALITY AS k(...)
        //            ARRAY(SELECT ... FROM generate_series(1, array_length(string_to_array(...))))
        // 索引元数据(pg_index/pg_index_columns/pg_am)与 MySQL SHOW INDEX 同源、从真实 TableDef 展开。
        // 这里按原查询的投影别名生成与 MySQL 侧一致的真实索引行,避免 42601 / Unknown column。
        {
            std::string low = lower_copy(sql);
            bool has_pg_index = low.find("pg_index") != std::string::npos;
            bool has_table_func = sql_has_word(sql, "unnest") ||
                                  sql_has_word(sql, "generate_series") ||
                                  low.find("array_agg(") != std::string::npos ||
                                  low.find("array(") != std::string::npos;
            if (cls == SqlClass::Select && has_pg_index && has_table_func) {
                // 用 lexer 提取顶层 SELECT 投影的 `AS alias` 列名与所有字符串字面量。
                parser::Lexer lx(sql);
                std::vector<parser::Token> toks;
                while (true) {
                    auto t = lx.next();
                    if (t.kind == parser::TokenKind::Eof) break;
                    toks.push_back(std::move(t));
                }
                using TK = parser::TokenKind;
                std::vector<std::string> aliases;
                size_t ti = 0;
                while (ti < toks.size() && toks[ti].kind != TK::KwSelect) ++ti;
                if (ti < toks.size()) {
                    ++ti;  // 跳过顶层 SELECT
                    int depth = 0;
                    std::vector<parser::Token> proj_toks;
                    for (; ti < toks.size(); ++ti) {
                        auto k = toks[ti].kind;
                        if (k == TK::LParen) { ++depth; proj_toks.push_back(toks[ti]); continue; }
                        if (k == TK::RParen) { --depth; proj_toks.push_back(toks[ti]); continue; }
                        if (depth == 0 && (k == TK::KwFrom || k == TK::KwWhere)) break;
                        proj_toks.push_back(toks[ti]);
                    }
                    // 按顶层逗号切分投影项,取每项 `AS alias` 的别名作为列名
                    std::vector<std::vector<parser::Token>> items(1);
                    depth = 0;
                    for (const auto& t : proj_toks) {
                        if (t.kind == TK::LParen) ++depth;
                        else if (t.kind == TK::RParen) --depth;
                        if (t.kind == TK::Comma && depth == 0) { items.emplace_back(); continue; }
                        items.back().push_back(t);
                    }
                    for (const auto& seg : items) {
                        // 取顶层(括号深度 0)最后一个 `AS alias`,避免 ARRAY(SELECT ... AS pos(n)) 误取内层别名
                        int d = 0;
                        std::string name;
                        for (size_t k = 0; k + 1 < seg.size(); ++k) {
                            if (seg[k].kind == TK::LParen) { ++d; continue; }
                            if (seg[k].kind == TK::RParen) { --d; continue; }
                            if (d == 0 && seg[k].kind == TK::KwAs)
                                name = seg[k + 1].text;
                        }
                        if (!name.empty()) aliases.push_back(name);
                    }
                }
                if (aliases.empty()) {
                    aliases = {"index_name", "column_name", "is_unique", "seq_in_index", "index_type"};
                }
                // 基于 token 精确定位目标表与库:
                //   - 通用:`relname = '...'` / `nspname = '...'`
                //   - DBeaver `t.oid = (CASE ... quote_ident($1) ... quote_ident($2) END)::regclass`
                //     绑定后形如 quote_ident('employees') / quote_ident('dept_emp'),
                //     其中 quote_ident 的最后一个字面量即目标表名。
                std::string filter_tbl, filter_schema;
                std::string last_quote_ident;
                for (size_t k = 0; k + 2 < toks.size(); ++k) {
                    if (toks[k].kind == TK::Ident) {
                        std::string nm = lower_copy(toks[k].text);
                        if (toks[k + 1].kind == TK::Eq && toks[k + 2].kind == TK::String) {
                            if (nm == "relname" && filter_tbl.empty()) filter_tbl = toks[k + 2].text;
                            else if (nm == "nspname" && filter_schema.empty()) filter_schema = toks[k + 2].text;
                        }
                        if (nm == "quote_ident" && toks[k + 1].kind == TK::LParen &&
                            toks[k + 2].kind == TK::String)
                            last_quote_ident = toks[k + 2].text;
                    }
                }
                if (filter_tbl.empty()) filter_tbl = last_quote_ident;
                // DBeaver(13 列/每索引一行) vs GoNavi(5 列/每索引列一行)
                bool per_index = false;
                for (auto& a : aliases) {
                    std::string l = lower_copy(a);
                    if (l == "columns" || l == "column_opclasses" ||
                        l == "key_options" || l == "constraint_backed" || l == "key_is_expression") {
                        per_index = true; break;
                    }
                }
                // 读取与 MySQL SHOW INDEX 同源的索引列清单并在 C++ 侧按字面量过滤
                auto irs = session_.execute(
                    "SELECT schema_name, table_name, index_name, column_name, is_unique, "
                    "seq_in_index, attnum, indisprimary FROM pg_index_columns "
                    "ORDER BY schema_name, table_name, index_name, seq_in_index");
                if (!irs.ok) return outcome_error_from_rs(irs);
                struct IdxCol {
                    std::string schema, table, index_name, column_name;
                    bool is_unique, is_primary;
                    int64_t seq, attnum;
                };
                std::vector<IdxCol> cols;
                for (auto& r : irs.rows) {
                    if (r.size() < 8) continue;
                    std::string schema = r[0].is_null() ? "" : r[0].v_str;
                    std::string table  = r[1].is_null() ? "" : r[1].v_str;
                    if (!filter_tbl.empty() && table != filter_tbl) continue;
                    // 客户端把当前连接库当作 public schema(n.nspname='public')
                    if (!filter_schema.empty()) {
                        std::string want = lower_copy(filter_schema) == "public"
                            ? session_.current_database : filter_schema;
                        if (schema != want) continue;
                    }
                    auto truthy = [](const types::Value& v) {
                        return !v.is_null() && (v.kind == types::Value::Kind::Bool
                            ? v.v_bool : (v.v_int != 0 || v.v_double != 0));
                    };
                    cols.push_back({schema, table,
                                    r[2].is_null() ? "" : r[2].v_str,
                                    r[3].is_null() ? "" : r[3].v_str,
                                    truthy(r[4]), truthy(r[7]),
                                    r[5].is_null() ? 1 : r[5].v_int,
                                    r[6].is_null() ? 0 : r[6].v_int});
                }
                for (auto& a : aliases) {
                    out.columns.push_back(a);
                    std::string l = lower_copy(a);
                    uint32_t oid = 0;  // 0 => 由 col_types 决定
                    SqlType ty = SqlType::Varchar;
                    if (l == "is_unique" || l == "is_primary" || l == "constraint_backed") ty = SqlType::Boolean;
                    else if (l == "seq_in_index" || l == "ordinality" || l == "nkeyatts") ty = SqlType::Int;
                    else if (l == "columns" || l == "column_opclasses") oid = pg::OID_TEXTARRAY;
                    else if (l == "key_is_expression") oid = pg::OID_BOOLARRAY;
                    else if (l == "key_options") oid = pg::OID_INT2ARRAY;
                    out.col_types.push_back(ty);
                    out.col_oids.push_back(oid);
                }
                auto pg_array = [](const std::vector<std::string>& elems) -> types::Value {
                    std::string s = "{";
                    for (size_t i = 0; i < elems.size(); ++i) {
                        if (i) s += ',';
                        s += elems[i];
                    }
                    s += '}';
                    return types::Value::make_string(s);
                };
                auto cell = [&](const std::string& alias,
                               const std::vector<IdxCol>* grp,
                               const IdxCol& c) -> types::Value {
                    std::string l = lower_copy(alias);
                    size_t n = grp ? grp->size() : 1;
                    if (l == "index_name") return types::Value::make_string(c.index_name);
                    if (l == "column_name") return types::Value::make_string(c.column_name);
                    if (l == "columns") {
                        std::vector<std::string> v;
                        if (grp) for (auto& g : *grp) v.push_back(g.column_name);
                        else v.push_back(c.column_name);
                        return pg_array(v);
                    }
                    if (l == "column_opclasses") {
                        std::vector<std::string> v(n, "btree");
                        return pg_array(v);
                    }
                    if (l == "is_unique") return types::Value::make_bool(c.is_unique);
                    if (l == "is_primary") return types::Value::make_bool(c.is_primary);
                    if (l == "constraint_backed") return types::Value::make_bool(c.is_primary);
                    if (l == "filter_expr") return types::Value::make_null();
                    if (l == "index_type") return types::Value::make_string("btree");
                    if (l == "nkeyatts") return types::Value::make_int(static_cast<int64_t>(n));
                    if (l == "indkey") {
                        std::string s;
                        if (grp) {
                            for (size_t i = 0; i < grp->size(); ++i) {
                                if (i) s += ' ';
                                s += std::to_string((*grp)[i].attnum);
                            }
                        } else s = std::to_string(c.attnum);
                        return types::Value::make_string(s);
                    }
                    if (l == "index_comment") return types::Value::make_string("");
                    if (l == "key_is_expression") return pg_array(std::vector<std::string>(n, "f"));
                    if (l == "key_options") return pg_array(std::vector<std::string>(n, "0"));
                    if (l == "seq_in_index" || l == "ordinality") return types::Value::make_int(c.seq);
                    return types::Value::make_null();
                };
                if (per_index) {
                    // 按 (schema, table, index_name) 分组,每索引一行
                    std::vector<std::vector<IdxCol>> groups;
                    for (auto& c : cols) {
                        if (groups.empty() || groups.back()[0].schema != c.schema ||
                            groups.back()[0].table != c.table ||
                            groups.back()[0].index_name != c.index_name)
                            groups.push_back({c});
                        else groups.back().push_back(c);
                    }
                    for (auto& g : groups) {
                        storage::Row row;
                        for (auto& a : aliases) row.push_back(cell(a, &g, g[0]));
                        out.rows.push_back(std::move(row));
                    }
                } else {
                    for (auto& c : cols) {
                        storage::Row row;
                        for (auto& a : aliases) row.push_back(cell(a, nullptr, c));
                        out.rows.push_back(std::move(row));
                    }
                }
                out.ok = true;
                out.tag = fmt::format("SELECT {}", out.rows.size());
                return out;
            }
        }

        auto rs = session_.execute(sql);
        if (!rs.ok) {
            out = outcome_error_from_rs(rs);
            if (!probe && session_.isInTransaction()) txn_failed_ = true;
            return out;
        }
        if (!probe && (cls == SqlClass::Commit || cls == SqlClass::Rollback)) txn_failed_ = false;
        return outcome_from_rs(rs, cls);
    }

    bool is_row_returning(const std::string& sql) {
        SqlClass cls = classify_sql(normalize_pg_sql(trim_copy(sql)));
        return cls == SqlClass::Select || cls == SqlClass::Show || cls == SqlClass::Explain;
    }

    /// 计算语句列描述(仅行返回语句;通过 NULL 参数探测,失败用 1 重试)
    bool describe_sql(const std::string& sql, const std::vector<int16_t>& resfmts,
                      std::vector<pg::FieldDesc>& fields, std::vector<SqlType>& col_types,
                      std::string& err_state, std::string& err_msg) {
        fields.clear();
        col_types.clear();
        if (!is_row_returning(sql)) return true;

        // 语句级 Describe 时 SQL 里可能仍有 $n:先替换为 NULL 探测
        std::string probe_sql = bind_pg_sql(sql, {});
        ExecOutcome out = execute_one(probe_sql, /*probe=*/true);
        if (!out.ok) {
            std::vector<std::string> ones;
            size_t pc = max_dollar_placeholder(sql);
            ones.assign(pc, "1");
            std::string probe2 = bind_pg_sql(sql, ones);
            out = execute_one(probe2, /*probe=*/true);
            if (!out.ok) {
                err_state = out.sqlstate.empty() ? "XX000" : out.sqlstate;
                err_msg = out.message;
                return false;
            }
        }
        if (out.columns.empty()) return true;
        col_types = out.col_types;
        if (col_types.size() < out.columns.size())
            col_types.resize(out.columns.size(), SqlType::Varchar);
        fields = build_fields(out.columns, col_types, resfmts, out.col_oids);
        return true;
    }

    /// 解析 portal 列描述:行返回语句直接执行并缓存结果(Describe(portal) 后 Execute 复用)
    bool resolve_portal_fields(Portal& portal, std::string& err_state, std::string& err_msg) {
        if (portal.fields_resolved) return true;
        if (!is_row_returning(portal.bound_sql)) {
            portal.fields_resolved = true;
            return true;
        }
        ExecOutcome out = execute_one(portal.bound_sql, /*probe=*/true);
        if (!out.ok) {
            err_state = out.sqlstate.empty() ? "XX000" : out.sqlstate;
            err_msg = out.message;
            return false;
        }
        portal.fields_resolved = true;
        portal.prefetched = true;
        portal.prefetch = out;
        if (!out.columns.empty()) {
            portal.col_types = out.col_types;
            portal.col_oids = out.col_oids;
            if (portal.col_types.size() < out.columns.size())
                portal.col_types.resize(out.columns.size(), SqlType::Varchar);
            portal.fields = build_fields(out.columns, portal.col_types, portal.result_formats,
                                         portal.col_oids);
        }
        return true;
    }

    // ---------------- 简单查询 ----------------

    bool send_simple_outcome(const ExecOutcome& out) {
        if (!out.columns.empty()) {
            auto fields = build_fields(out.columns, out.col_types, {}, out.col_oids);
            if (!send(pg::msg_row_description(fields))) return false;
            for (const auto& row : out.rows) {
                if (!send(pg::msg_data_row(row, fields, out.col_types))) return false;
            }
        }
        return send(pg::msg_command_complete(out.tag.empty() ? "OK" : out.tag));
    }

    bool handle_query(const std::string& sql) {
        dbg(fmt::format("[PG QUERY] {}\n", sql));
        auto stmts = split_statements(sql);
        if (stmts.empty()) {
            if (!send(pg::msg_empty_query_response())) return false;
            return send_ready();
        }
        for (const auto& s : stmts) {
            ExecOutcome out = execute_one(s);
            if (!out.ok) {
                dbg(fmt::format("[PG QUERY ERR] state={} msg={}\n", out.sqlstate, out.message));
                if (!send_outcome_error(out)) return false;
                break;
            }
            if (out.empty_query) {
                if (!send(pg::msg_empty_query_response())) return false;
                continue;
            }
            if (!send_simple_outcome(out)) return false;
            if (closing_) {
                // SHUTDOWN:通知后关闭当前连接
                return true;
            }
        }
        return send_ready();
    }

    // ---------------- 扩展查询 ----------------

    bool handle_parse(const std::vector<uint8_t>& body) {
        MsgReader r(body.data(), body.size());
        std::string name = r.cstr();
        std::string sql = r.cstr();
        int16_t nparams = r.i16();
        if (!r.ok || nparams < 0) {
            return send_extended_error("08P01", "invalid Parse message");
        }
        std::vector<uint32_t> oids;
        for (int16_t i = 0; i < nparams; ++i) oids.push_back(static_cast<uint32_t>(r.i32()));
        if (!r.ok) return send_extended_error("08P01", "invalid Parse message");

        if (!name.empty() && statements_.count(name)) {
            return send_extended_error("42P05", fmt::format("prepared statement \"{}\" already exists", name));
        }

        size_t max_idx = max_dollar_placeholder(sql);
        size_t param_count = std::max<size_t>(static_cast<size_t>(nparams), max_idx);
        oids.resize(param_count, 0);
        // 客户端未指定参数类型时(如 tokio-postgres 的 TYPEINFO_QUERY 发 types=[]),
        // 若 ParameterDescription 通告 OID=0,驱动会对 OID 0 再发 TYPEINFO_QUERY,
        // 而该查询的参数仍是 0 -> 无限递归(栈溢出/元数据加载卡死)。
        // 根据 SQL 上下文推断:`.oid = $n` / oid 列比较用 OID(26),否则用 text(25)。
        if (max_idx > 0) {
            std::string low = lower_copy(sql);
            bool oid_param = low.find(".oid = $") != std::string::npos ||
                             low.find("oid=$") != std::string::npos ||
                             low.find("rngtypid = $") != std::string::npos ||
                             low.find("enumtypid = $") != std::string::npos ||
                             low.find("attrelid = $") != std::string::npos;
            for (size_t i = 0; i < oids.size(); ++i) {
                if (oids[i] == 0) oids[i] = oid_param ? pg::OID_OID : pg::OID_TEXT;
            }
        }

        PreparedStmt ps;
        ps.sql = sql;
        ps.param_oids = std::move(oids);
        ps.param_count = param_count;
        statements_[name] = std::move(ps);
        dbg(fmt::format("[PG PARSE] name='{}' params={} sql={}\n", name, param_count, sql));
        return send(pg::msg_parse_complete());
    }

    bool handle_bind(const std::vector<uint8_t>& body) {
        MsgReader r(body.data(), body.size());
        std::string portal_name = r.cstr();
        std::string stmt_name = r.cstr();
        int16_t nfmt = r.i16();
        if (!r.ok || nfmt < 0) return send_extended_error("08P01", "invalid Bind message");
        std::vector<int16_t> fmts;
        for (int16_t i = 0; i < nfmt; ++i) fmts.push_back(r.i16());

        int16_t nparams = r.i16();
        if (!r.ok || nparams < 0) return send_extended_error("08P01", "invalid Bind message");

        struct RawParam { bool is_null = false; std::string bytes; };
        std::vector<RawParam> raw(static_cast<size_t>(nparams));
        for (int16_t i = 0; i < nparams; ++i) {
            int32_t len = r.i32();
            if (!r.ok) return send_extended_error("08P01", "invalid Bind message");
            if (len == -1) { raw[i].is_null = true; continue; }
            if (len < 0) return send_extended_error("08P01", "invalid parameter length in Bind");
            if (!r.bytes(static_cast<size_t>(len), raw[i].bytes))
                return send_extended_error("08P01", "invalid Bind message");
        }

        int16_t nres = r.i16();
        if (!r.ok || nres < 0) return send_extended_error("08P01", "invalid Bind message");
        std::vector<int16_t> resfmts;
        for (int16_t i = 0; i < nres; ++i) resfmts.push_back(r.i16());
        if (!r.ok) return send_extended_error("08P01", "invalid Bind message");

        auto sit = statements_.find(stmt_name);
        if (sit == statements_.end()) {
            return send_extended_error("26000",
                fmt::format("prepared statement \"{}\" does not exist", stmt_name));
        }
        const PreparedStmt& ps = sit->second;

        std::vector<std::string> literals;
        literals.reserve(static_cast<size_t>(nparams));
        for (int16_t i = 0; i < nparams; ++i) {
            if (raw[i].is_null) { literals.push_back("NULL"); continue; }
            int16_t fmt = 0;
            if (fmts.size() == 1) fmt = fmts[0];
            else if (static_cast<size_t>(i) < fmts.size()) fmt = fmts[static_cast<size_t>(i)];
            uint32_t oid = (static_cast<size_t>(i) < ps.param_oids.size()) ? ps.param_oids[static_cast<size_t>(i)] : 0;
            if (fmt == 0) {
                literals.push_back(text_param_to_literal(raw[i].bytes, oid));
            } else if (fmt == 1) {
                std::string lit, err;
                if (!binary_param_to_literal(reinterpret_cast<const uint8_t*>(raw[i].bytes.data()),
                                             raw[i].bytes.size(), oid, lit, err)) {
                    return send_extended_error("0A000", err);
                }
                literals.push_back(std::move(lit));
            } else {
                return send_extended_error("08P01", fmt::format("unsupported parameter format code {}", fmt));
            }
        }

        Portal portal;
        portal.stmt_name = stmt_name;
        portal.bound_sql = bind_pg_sql(ps.sql, literals);
        portal.result_formats = std::move(resfmts);
        portals_[portal_name] = std::move(portal);
        dbg(fmt::format("[PG BIND] portal='{}' stmt='{}' params={} sql={}\n",
                        portal_name, stmt_name, nparams, portals_[portal_name].bound_sql));
        return send(pg::msg_bind_complete());
    }

    bool handle_describe(const std::vector<uint8_t>& body) {
        MsgReader r(body.data(), body.size());
        uint8_t kind = r.u8();
        std::string name = r.cstr();
        if (!r.ok) return send_extended_error("08P01", "invalid Describe message");

        if (kind == 'S') {
            auto it = statements_.find(name);
            if (it == statements_.end()) {
                return send_extended_error("26000",
                    fmt::format("prepared statement \"{}\" does not exist", name));
            }
            const PreparedStmt& ps = it->second;
            std::vector<uint32_t> oids = ps.param_oids;
            oids.resize(ps.param_count, 0);
            if (!send(pg::msg_parameter_description(oids))) return false;

            std::vector<pg::FieldDesc> fields;
            std::vector<SqlType> col_types;
            std::string err_state, err_msg;
            if (!describe_sql(ps.sql, {}, fields, col_types, err_state, err_msg)) {
                return send_extended_error(err_state, err_msg);
            }
            if (fields.empty()) return send(pg::msg_no_data());
            return send(pg::msg_row_description(fields));
        }
        if (kind == 'P') {
            auto it = portals_.find(name);
            if (it == portals_.end()) {
                return send_extended_error("34000", fmt::format("portal \"{}\" does not exist", name));
            }
            Portal& portal = it->second;
            std::string err_state, err_msg;
            if (!resolve_portal_fields(portal, err_state, err_msg)) {
                return send_extended_error(err_state, err_msg);
            }
            if (portal.fields.empty()) return send(pg::msg_no_data());
            return send(pg::msg_row_description(portal.fields));
        }
        return send_extended_error("08P01", fmt::format("invalid Describe target '{}'", static_cast<char>(kind)));
    }

    bool handle_execute(const std::vector<uint8_t>& body) {
        MsgReader r(body.data(), body.size());
        std::string portal_name = r.cstr();
        int32_t max_rows = r.i32();
        if (!r.ok) return send_extended_error("08P01", "invalid Execute message");

        auto it = portals_.find(portal_name);
        if (it == portals_.end()) {
            return send_extended_error("34000", fmt::format("portal \"{}\" does not exist", portal_name));
        }
        Portal& portal = it->second;
        if (portal.done) {
            return send(pg::msg_command_complete(portal.tag.empty() ? "OK" : portal.tag));
        }

        if (!portal.executed) {
            ExecOutcome out;
            if (portal.prefetched) {
                out = portal.prefetch;
            } else {
                out = execute_one(portal.bound_sql);
            }
            if (!out.ok) {
                skip_until_sync_ = true;
                portal.done = true;
                return send_outcome_error(out);
            }
            portal.executed = true;
            portal.tag = out.tag;
            if (out.empty_query) {
                portal.done = true;
                return send(pg::msg_empty_query_response());
            }
            if (out.columns.empty()) {
                portal.done = true;
                return send(pg::msg_command_complete(out.tag.empty() ? "OK" : out.tag));
            }
            portal.has_rows = true;
            portal.cursor = 0;
            portal.prefetch.columns = out.columns;
            portal.prefetch.col_types = out.col_types;
            portal.prefetch.col_oids = out.col_oids;
            portal.prefetch.rows = std::move(out.rows);
            if (!portal.fields_resolved || portal.fields.size() != out.columns.size()) {
                portal.col_types = out.col_types;
                portal.col_oids = out.col_oids;
                if (portal.col_types.size() < out.columns.size())
                    portal.col_types.resize(out.columns.size(), SqlType::Varchar);
                portal.fields = build_fields(out.columns, portal.col_types, portal.result_formats,
                                             portal.col_oids);
                portal.fields_resolved = true;
            } else if (portal.col_types.size() < out.columns.size()) {
                portal.col_types.resize(out.columns.size(), SqlType::Varchar);
            }
        }

        if (portal.has_rows) {
            const auto& rows = portal.prefetch.rows;
            size_t remaining = rows.size() - portal.cursor;
            size_t send_n = remaining;
            if (max_rows > 0 && remaining > static_cast<size_t>(max_rows))
                send_n = static_cast<size_t>(max_rows);
            for (size_t k = 0; k < send_n; ++k) {
                if (!send(pg::msg_data_row(rows[portal.cursor + k], portal.fields, portal.col_types)))
                    return false;
            }
            portal.cursor += send_n;
            if (portal.cursor < rows.size()) {
                return send(pg::msg_portal_suspended());
            }
            portal.done = true;
            // 分页执行时 CommandComplete 的 SELECT n 只计本次 Execute 取出的行数(PG 语义)
            std::string tag = portal.tag.empty() ? "OK" : portal.tag;
            if (tag.rfind("SELECT ", 0) == 0)
                tag = "SELECT " + std::to_string(send_n);
            return send(pg::msg_command_complete(tag));
        }
        portal.done = true;
        return send(pg::msg_command_complete(portal.tag.empty() ? "OK" : portal.tag));
    }

    bool handle_close(const std::vector<uint8_t>& body) {
        MsgReader r(body.data(), body.size());
        uint8_t kind = r.u8();
        std::string name = r.cstr();
        if (!r.ok) return send_extended_error("08P01", "invalid Close message");
        if (kind == 'S') statements_.erase(name);
        else if (kind == 'P') portals_.erase(name);
        else return send_extended_error("08P01", fmt::format("invalid Close target '{}'", static_cast<char>(kind)));
        return send(pg::msg_close_complete());
    }

    bool handle_sync() {
        skip_until_sync_ = false;
        // 结束隐式扩展查询周期:清理未命名 portal(PG 语义)
        portals_.erase("");
        return send_ready();
    }

    // ---------------- 命令循环 ----------------

    void command_loop() {
        while (!g_shutdown_requested.load(std::memory_order_relaxed) || closing_) {
            uint8_t type = 0;
            std::vector<uint8_t> body;
            if (!pg::recv_message(fd_, type, body)) {
                dbg("[PG FAIL] command read (EOF/reset)\n");
                break;
            }
            dbg(fmt::format("[PG CMD] type='{}' len={} {}\n",
                            static_cast<char>(type), body.size(), hex_dump(body.data(), body.size())));

            if (type == 'X') {  // Terminate
                dbg("[PG CMD] Terminate\n");
                break;
            }
            if (skip_until_sync_ && type != 'S') {
                // 错误后忽略直到 Sync
                continue;
            }
            bool ok = true;
            switch (type) {
                case 'Q': {
                    std::string sql(body.begin(), body.end());
                    while (!sql.empty() && sql.back() == '\0') sql.pop_back();
                    ok = handle_query(sql);
                    break;
                }
                case 'P': ok = handle_parse(body); break;
                case 'B': ok = handle_bind(body); break;
                case 'D': ok = handle_describe(body); break;
                case 'E': ok = handle_execute(body); break;
                case 'C': ok = handle_close(body); break;
                case 'S': ok = handle_sync(); break;
                case 'H': break;  // Flush:消息立即发送,无需额外动作
                case 'd': case 'c': case 'f': break;  // COPY 数据:未实现 COPY,忽略
                case 'p': break;  // 非预期密码消息:忽略
                default:
                    ok = send_extended_error("08P01",
                        fmt::format("unsupported frontend message type '{}'", static_cast<char>(type)));
                    break;
            }
            if (!ok) break;
            if (closing_ && type == 'Q') break;
        }
    }
};

} // anonymous namespace

int run_pg_server(const ServerConfig& cfg) {
    const uint16_t listen_port = (cfg.protocol == WireProtocol::Both) ? cfg.pg_port : cfg.port;
    int listen_fd = make_listen_socket(listen_port, "PostgreSQL");
    if (listen_fd < 0) {
        g_shutdown_requested.store(true, std::memory_order_relaxed);
        return 1;
    }

    install_shutdown_handlers();
    std::atomic<uint32_t> next_tid{1};

    while (!g_shutdown_requested.load(std::memory_order_relaxed)) {
        fd_set readfds;
        FD_ZERO(&readfds);
        FD_SET(listen_fd, &readfds);
        timeval tv{};
        tv.tv_sec = 0;
        tv.tv_usec = 200 * 1000;
        int ready = ::select(listen_fd + 1, &readfds, nullptr, nullptr, &tv);
        if (ready < 0) {
#ifdef _WIN32
            if (WSAGetLastError() == WSAEINTR) continue;
#else
            if (errno == EINTR) continue;
#endif
            if (g_shutdown_requested.load(std::memory_order_relaxed)) break;
            fmt::print(stderr, "pg select failed\n");
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            continue;
        }
        if (ready == 0) continue;

        struct sockaddr_in addr;
        socklen_t addr_len = sizeof(addr);
        int client = ::accept(listen_fd, reinterpret_cast<struct sockaddr*>(&addr), &addr_len);
        if (client < 0) {
            if (g_shutdown_requested.load(std::memory_order_relaxed)) break;
            fmt::print(stderr, "pg accept failed\n");
            continue;
        }
        uint32_t tid = next_tid.fetch_add(1);
        fmt::print("[pg conn] new client tid={}\n", tid);
        g_active_connections.fetch_add(1, std::memory_order_relaxed);
        std::thread([client, cfg, tid, listen_port]() {
            PgConnection conn(client, cfg, tid, listen_port);
            conn.run();
            close_fd(client);
            g_active_connections.fetch_sub(1, std::memory_order_relaxed);
            fmt::print("[pg conn] closed tid={}\n", tid);
        }).detach();
    }

    fmt::print("[pg server] shutdown requested — no longer accepting connections\n");
    close_fd(listen_fd);

    for (int i = 0; i < 300 && g_active_connections.load(std::memory_order_relaxed) > 0; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));

    return 0;
}

} // namespace sqltiny::net
