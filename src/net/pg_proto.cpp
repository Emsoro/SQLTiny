#include "net/pg_proto.h"
#include "net/server_config.h"
#include <fmt/format.h>
#include <algorithm>
#include <cmath>
#include <cstring>

namespace sqltiny::net::pg {

namespace {

class Writer {
public:
    std::vector<uint8_t> b;

    void u8(uint8_t v) { b.push_back(v); }
    void u16(uint16_t v) {
        b.push_back(static_cast<uint8_t>(v >> 8));
        b.push_back(static_cast<uint8_t>(v & 0xff));
    }
    void i16(int16_t v) { u16(static_cast<uint16_t>(v)); }
    void u32(uint32_t v) {
        b.push_back(static_cast<uint8_t>(v >> 24));
        b.push_back(static_cast<uint8_t>((v >> 16) & 0xff));
        b.push_back(static_cast<uint8_t>((v >> 8) & 0xff));
        b.push_back(static_cast<uint8_t>(v & 0xff));
    }
    void i32(int32_t v) { u32(static_cast<uint32_t>(v)); }
    void i64(int64_t v) {
        uint64_t u = static_cast<uint64_t>(v);
        u32(static_cast<uint32_t>(u >> 32));
        u32(static_cast<uint32_t>(u & 0xffffffffu));
    }
    void bytes(const void* p, size_t n) {
        const auto* q = static_cast<const uint8_t*>(p);
        b.insert(b.end(), q, q + n);
    }
    void str(const std::string& s) { bytes(s.data(), s.size()); }
    void cstr(const std::string& s) { str(s); u8(0); }
};

std::vector<uint8_t> typed_message(uint8_t type, const Writer& w) {
    std::vector<uint8_t> out;
    uint32_t len = static_cast<uint32_t>(w.b.size() + 4);
    out.reserve(w.b.size() + 5);
    out.push_back(type);
    out.push_back(static_cast<uint8_t>(len >> 24));
    out.push_back(static_cast<uint8_t>((len >> 16) & 0xff));
    out.push_back(static_cast<uint8_t>((len >> 8) & 0xff));
    out.push_back(static_cast<uint8_t>(len & 0xff));
    out.insert(out.end(), w.b.begin(), w.b.end());
    return out;
}

void append_hex(std::string& out, const uint8_t* p, size_t n) {
    static const char* digits = "0123456789abcdef";
    out.reserve(out.size() + n * 2);
    for (size_t i = 0; i < n; ++i) {
        out.push_back(digits[p[i] >> 4]);
        out.push_back(digits[p[i] & 0x0f]);
    }
}

bool parse_int_str(const std::string& s, int& out) {
    if (s.empty()) return false;
    size_t i = 0;
    bool neg = false;
    if (s[i] == '-' || s[i] == '+') { neg = (s[i] == '-'); ++i; }
    if (i >= s.size()) return false;
    int v = 0;
    for (; i < s.size(); ++i) {
        if (s[i] < '0' || s[i] > '9') return false;
        v = v * 10 + (s[i] - '0');
        if (v > 100000000) return false;
    }
    out = neg ? -v : v;
    return true;
}

/// 解析 "YYYY-MM-DD" 前缀
bool parse_date_prefix(const std::string& s, int& y, unsigned& m, unsigned& d) {
    if (s.size() < 10) return false;
    if (s[4] != '-' || s[7] != '-') return false;
    int mm = 0, dd = 0;
    if (!parse_int_str(s.substr(0, 4), y)) return false;
    if (!parse_int_str(s.substr(5, 2), mm)) return false;
    if (!parse_int_str(s.substr(8, 2), dd)) return false;
    if (mm < 1 || mm > 12 || dd < 1 || dd > 31) return false;
    m = static_cast<unsigned>(mm);
    d = static_cast<unsigned>(dd);
    return true;
}

/// 解析 "HH:MM:SS[.frac]" 前缀为微秒
bool parse_time_prefix(const std::string& s, int64_t& micros) {
    if (s.size() < 8 || s[2] != ':' || s[5] != ':') return false;
    int hh = 0, mm = 0, ss = 0;
    if (!parse_int_str(s.substr(0, 2), hh)) return false;
    if (!parse_int_str(s.substr(3, 2), mm)) return false;
    if (!parse_int_str(s.substr(6, 2), ss)) return false;
    int64_t us = 0;
    if (s.size() > 8 && s[8] == '.') {
        int64_t scale = 100000;
        for (size_t i = 9; i < s.size() && scale > 0; ++i, scale /= 10) {
            if (s[i] < '0' || s[i] > '9') break;
            us += (s[i] - '0') * scale;
        }
    }
    micros = ((static_cast<int64_t>(hh) * 3600 + mm * 60 + ss) * 1000000) + us;
    return true;
}

bool value_truthy(const types::Value& v) {
    using types::Value;
    switch (v.kind) {
        case Value::Kind::Bool:   return v.v_bool;
        case Value::Kind::Int64:  return v.v_int != 0;
        case Value::Kind::Double: return v.v_double != 0.0;
        case Value::Kind::String:
            return !(v.v_str.empty() || v.v_str == "0" || v.v_str == "f" ||
                     v.v_str == "F" || v.v_str == "false" || v.v_str == "FALSE");
        default: return false;
    }
}

} // namespace

// ============================================================
// OID / 类型
// ============================================================

uint32_t oid_for_type(types::SqlType t) {
    using types::SqlType;
    switch (t) {
        case SqlType::Null:      return OID_UNKNOWN;
        case SqlType::Boolean:   return OID_BOOL;
        case SqlType::TinyInt:   return OID_INT2;
        case SqlType::SmallInt:  return OID_INT2;
        case SqlType::Int:       return OID_INT4;
        case SqlType::BigInt:    return OID_INT8;
        case SqlType::Decimal:   return OID_NUMERIC;
        case SqlType::Float:     return OID_FLOAT4;
        case SqlType::Double:    return OID_FLOAT8;
        case SqlType::Char:      return OID_BPCHAR;
        case SqlType::Varchar:   return OID_VARCHAR;
        case SqlType::Text:      return OID_TEXT;
        case SqlType::Binary:    return OID_BYTEA;
        case SqlType::Varbinary: return OID_BYTEA;
        case SqlType::Blob:      return OID_BYTEA;
        case SqlType::Date:      return OID_DATE;
        case SqlType::Time:      return OID_TIME;
        case SqlType::DateTime:  return OID_TIMESTAMP;
        case SqlType::Timestamp: return OID_TIMESTAMP;
        case SqlType::Interval:  return OID_INTERVAL;
        case SqlType::Json:      return OID_JSON;
        default:                 return OID_TEXT;
    }
}

int16_t typlen_for_oid(uint32_t oid) {
    switch (oid) {
        case OID_BOOL:        return 1;
        case OID_INT2:        return 2;
        case OID_INT4:
        case OID_OID:         return 4;
        case OID_INT8:        return 8;
        case OID_FLOAT4:      return 4;
        case OID_FLOAT8:      return 8;
        case OID_DATE:        return 4;
        case OID_TIME:        return 8;
        case OID_TIMESTAMP:
        case OID_TIMESTAMPTZ: return 8;
        default:              return -1;
    }
}

bool oid_supports_binary(uint32_t oid) {
    switch (oid) {
        case OID_BOOL:
        case OID_BYTEA:
        case OID_INT2:
        case OID_INT4:
        case OID_INT8:
        case OID_OID:
        case OID_FLOAT4:
        case OID_FLOAT8:
        case OID_TEXT:
        case OID_VARCHAR:
        case OID_BPCHAR:
        case OID_JSON:
        case OID_JSONB:
        case OID_UNKNOWN:
        case OID_DATE:
        case OID_TIME:
        case OID_TIMESTAMP:
        case OID_TIMESTAMPTZ:
            return true;
        default:
            return false;
    }
}

// ============================================================
// 日期换算
// ============================================================

int64_t days_from_civil(int y, unsigned m, unsigned d) {
    y -= m <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<int64_t>(doe) - 719468;
}

void civil_from_days(int64_t z, int& y, unsigned& m, unsigned& d) {
    z += 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = static_cast<unsigned>(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    y = static_cast<int>(yoe) + static_cast<int>(era * 400);
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    d = doy - (153 * mp + 2) / 5 + 1;
    m = mp + (mp < 10 ? 3 : -9);
    y += (m <= 2);
}

// ============================================================
// 值格式化
// ============================================================

std::string format_value_text(const types::Value& v, types::SqlType t) {
    using namespace sqltiny::types;
    if (v.is_null()) return "";

    // 布尔列按 PG text 格式输出 t/f
    if (t == SqlType::Boolean) return value_truthy(v) ? "t" : "f";

    switch (v.kind) {
        case Value::Kind::Bool:
            return v.v_bool ? "1" : "0";
        case Value::Kind::Int64:
            return std::to_string(v.v_int);
        case Value::Kind::Double: {
            if (std::isnan(v.v_double)) return "NaN";
            if (std::isinf(v.v_double)) return v.v_double > 0 ? "Infinity" : "-Infinity";
            // 整型列里的整数值 double 按整数文本输出,避免客户端按列类型解析失败
            if (is_integer(t) && v.v_double == std::floor(v.v_double) &&
                std::fabs(v.v_double) < 9.3e18) {
                return fmt::format("{:.0f}", v.v_double);
            }
            return fmt::format("{}", v.v_double);
        }
        case Value::Kind::String:
            if (is_binary(t)) {
                std::string out = "\\x";
                append_hex(out, reinterpret_cast<const uint8_t*>(v.v_str.data()), v.v_str.size());
                return out;
            }
            return v.v_str;
        case Value::Kind::Blob: {
            std::string out = "\\x";
            append_hex(out, v.v_blob.data(), v.v_blob.size());
            return out;
        }
        case Value::Kind::Date:
            return fmt::format("{:04d}-{:02d}-{:02d}", v.v_date.year, v.v_date.month, v.v_date.day);
        case Value::Kind::Time: {
            std::string s = fmt::format("{:02d}:{:02d}:{:02d}", v.v_time.hour, v.v_time.minute, v.v_time.second);
            if (v.v_time.millis) s += fmt::format(".{:03d}", v.v_time.millis);
            return s;
        }
        case Value::Kind::DateTime: {
            std::string s = fmt::format("{:04d}-{:02d}-{:02d} {:02d}:{:02d}:{:02d}",
                                        v.v_dt.year, v.v_dt.month, v.v_dt.day,
                                        v.v_dt.hour, v.v_dt.minute, v.v_dt.second);
            if (v.v_dt.millis) s += fmt::format(".{:03d}", v.v_dt.millis);
            return s;
        }
        default:
            return v.to_string();
    }
}

std::vector<uint8_t> encode_value_binary(const types::Value& v, types::SqlType t, bool& ok) {
    using namespace sqltiny::types;
    ok = true;
    Writer w;
    if (v.is_null()) { ok = false; return {}; }
    const uint32_t oid = oid_for_type(t);

    auto to_int = [&](int64_t& out) -> bool {
        if (v.kind == Value::Kind::Int64) { out = v.v_int; return true; }
        if (v.kind == Value::Kind::Bool) { out = v.v_bool ? 1 : 0; return true; }
        if (v.kind == Value::Kind::Double) {
            if (std::isnan(v.v_double) || std::isinf(v.v_double)) return false;
            out = static_cast<int64_t>(v.v_double);
            return true;
        }
        return v.try_to_int(out);
    };
    auto to_double = [&](double& out) -> bool {
        if (v.kind == Value::Kind::Double) { out = v.v_double; return true; }
        if (v.kind == Value::Kind::Int64) { out = static_cast<double>(v.v_int); return true; }
        if (v.kind == Value::Kind::Bool) { out = v.v_bool ? 1.0 : 0.0; return true; }
        return v.try_to_double(out);
    };
    auto string_of = [&]() -> std::string {
        if (v.kind == Value::Kind::String) return v.v_str;
        return format_value_text(v, t);
    };

    switch (oid) {
        case OID_BOOL: {
            w.u8(value_truthy(v) ? 1 : 0);
            return w.b;
        }
        case OID_INT2: {
            int64_t x = 0;
            if (!to_int(x)) { ok = false; return {}; }
            w.i16(static_cast<int16_t>(x));
            return w.b;
        }
        case OID_INT4:
        case OID_OID: {
            int64_t x = 0;
            if (!to_int(x)) { ok = false; return {}; }
            w.i32(static_cast<int32_t>(x));
            return w.b;
        }
        case OID_INT8: {
            int64_t x = 0;
            if (!to_int(x)) { ok = false; return {}; }
            w.i64(x);
            return w.b;
        }
        case OID_FLOAT4: {
            double d = 0;
            if (!to_double(d)) { ok = false; return {}; }
            float f = static_cast<float>(d);
            uint32_t bits = 0;
            std::memcpy(&bits, &f, 4);
            w.u32(bits);
            return w.b;
        }
        case OID_FLOAT8: {
            double d = 0;
            if (!to_double(d)) { ok = false; return {}; }
            uint64_t bits = 0;
            std::memcpy(&bits, &d, 8);
            w.u32(static_cast<uint32_t>(bits >> 32));
            w.u32(static_cast<uint32_t>(bits & 0xffffffffu));
            return w.b;
        }
        case OID_TEXT:
        case OID_VARCHAR:
        case OID_BPCHAR:
        case OID_JSON:
        case OID_JSONB:
        case OID_UNKNOWN: {
            std::string s = string_of();
            w.bytes(s.data(), s.size());
            return w.b;
        }
        case OID_BYTEA: {
            if (v.kind == Value::Kind::Blob) {
                w.bytes(v.v_blob.data(), v.v_blob.size());
            } else if (v.kind == Value::Kind::String) {
                w.bytes(v.v_str.data(), v.v_str.size());
            } else {
                std::string s = format_value_text(v, t);
                w.bytes(s.data(), s.size());
            }
            return w.b;
        }
        case OID_DATE: {
            int y = 0; unsigned m = 0, d = 0;
            if (v.kind == Value::Kind::Date) {
                y = v.v_date.year; m = v.v_date.month; d = v.v_date.day;
            } else if (v.kind == Value::Kind::DateTime) {
                y = v.v_dt.year; m = v.v_dt.month; d = v.v_dt.day;
            } else if (v.kind == Value::Kind::String) {
                if (!parse_date_prefix(v.v_str, y, m, d)) { ok = false; return {}; }
            } else {
                ok = false; return {};
            }
            int64_t days = days_from_civil(y, m, d) - PG_EPOCH_DAYS_FROM_UNIX;
            w.i32(static_cast<int32_t>(days));
            return w.b;
        }
        case OID_TIME: {
            int64_t us = 0;
            if (v.kind == Value::Kind::Time) {
                us = ((static_cast<int64_t>(v.v_time.hour) * 3600 + v.v_time.minute * 60 + v.v_time.second) *
                      1000000) + static_cast<int64_t>(v.v_time.millis) * 1000;
            } else if (v.kind == Value::Kind::DateTime) {
                us = ((static_cast<int64_t>(v.v_dt.hour) * 3600 + v.v_dt.minute * 60 + v.v_dt.second) *
                      1000000) + static_cast<int64_t>(v.v_dt.millis) * 1000;
            } else if (v.kind == Value::Kind::String) {
                if (!parse_time_prefix(v.v_str, us)) { ok = false; return {}; }
            } else {
                ok = false; return {};
            }
            w.i64(us);
            return w.b;
        }
        case OID_TIMESTAMP:
        case OID_TIMESTAMPTZ: {
            int y = 0; unsigned m = 0, d = 0;
            int64_t us_of_day = 0;
            if (v.kind == Value::Kind::DateTime) {
                y = v.v_dt.year; m = v.v_dt.month; d = v.v_dt.day;
                us_of_day = ((static_cast<int64_t>(v.v_dt.hour) * 3600 + v.v_dt.minute * 60 + v.v_dt.second) *
                             1000000) + static_cast<int64_t>(v.v_dt.millis) * 1000;
            } else if (v.kind == Value::Kind::Date) {
                y = v.v_date.year; m = v.v_date.month; d = v.v_date.day;
            } else if (v.kind == Value::Kind::String) {
                if (!parse_date_prefix(v.v_str, y, m, d)) { ok = false; return {}; }
                if (v.v_str.size() > 11) {
                    if (!parse_time_prefix(v.v_str.substr(11), us_of_day)) { ok = false; return {}; }
                }
            } else {
                ok = false; return {};
            }
            int64_t days = days_from_civil(y, m, d) - PG_EPOCH_DAYS_FROM_UNIX;
            w.i64(days * 86400LL * 1000000LL + us_of_day);
            return w.b;
        }
        default:
            ok = false;
            return {};
    }
}

// ============================================================
// 消息编码
// ============================================================

std::vector<uint8_t> msg_auth_ok() {
    Writer w;
    w.i32(0);
    return typed_message('R', w);
}

std::vector<uint8_t> msg_auth_cleartext_password() {
    Writer w;
    w.i32(3);
    return typed_message('R', w);
}

std::vector<uint8_t> msg_parameter_status(const std::string& name, const std::string& value) {
    Writer w;
    w.cstr(name);
    w.cstr(value);
    return typed_message('S', w);
}

std::vector<uint8_t> msg_backend_key_data(int32_t pid, int32_t secret) {
    Writer w;
    w.i32(pid);
    w.i32(secret);
    return typed_message('K', w);
}

std::vector<uint8_t> msg_ready_for_query(char txn_status) {
    Writer w;
    w.u8(static_cast<uint8_t>(txn_status));
    return typed_message('Z', w);
}

static std::vector<uint8_t> error_or_notice(uint8_t type, const std::string& sqlstate,
                                            const std::string& message,
                                            const std::string& detail,
                                            const std::string& severity) {
    Writer w;
    w.u8('S'); w.cstr(severity);
    w.u8('V'); w.cstr(severity);
    w.u8('C'); w.cstr(sqlstate);
    w.u8('M'); w.cstr(message);
    if (!detail.empty()) { w.u8('D'); w.cstr(detail); }
    w.u8(0);
    return typed_message(type, w);
}

std::vector<uint8_t> msg_error_response(const std::string& sqlstate,
                                        const std::string& message,
                                        const std::string& detail,
                                        const std::string& severity) {
    return error_or_notice('E', sqlstate, message, detail, severity);
}

std::vector<uint8_t> msg_notice_response(const std::string& sqlstate,
                                         const std::string& message,
                                         const std::string& severity) {
    return error_or_notice('N', sqlstate, message, "", severity);
}

std::vector<uint8_t> msg_row_description(const std::vector<FieldDesc>& fields) {
    Writer w;
    w.u16(static_cast<uint16_t>(fields.size()));
    for (const auto& f : fields) {
        w.cstr(f.name);
        w.u32(0);                          // table oid
        w.i16(0);                          // attribute number
        w.u32(f.type_oid);
        w.i16(f.type_size);
        w.i32(f.type_modifier);
        w.i16(f.format);
    }
    return typed_message('T', w);
}

std::vector<uint8_t> msg_data_row(const storage::Row& row,
                                  const std::vector<FieldDesc>& fields,
                                  const std::vector<types::SqlType>& types) {
    Writer w;
    size_t n = fields.size();
    w.u16(static_cast<uint16_t>(n));
    for (size_t i = 0; i < n; ++i) {
        if (i >= row.size() || row[i].is_null()) {
            w.i32(-1);
            continue;
        }
        auto t = (i < types.size()) ? types[i] : types::SqlType::Varchar;
        int16_t fmt = (i < fields.size()) ? fields[i].format : 0;
        if (fmt == 1) {
            bool ok = false;
            auto bytes = encode_value_binary(row[i], t, ok);
            if (ok) {
                w.i32(static_cast<int32_t>(bytes.size()));
                w.bytes(bytes.data(), bytes.size());
                continue;
            }
        }
        std::string txt = format_value_text(row[i], t);
        w.i32(static_cast<int32_t>(txt.size()));
        w.bytes(txt.data(), txt.size());
    }
    return typed_message('D', w);
}

std::vector<uint8_t> msg_command_complete(const std::string& tag) {
    Writer w;
    w.cstr(tag);
    return typed_message('C', w);
}

std::vector<uint8_t> msg_empty_query_response() {
    return typed_message('I', Writer{});
}

std::vector<uint8_t> msg_parse_complete() {
    return typed_message('1', Writer{});
}

std::vector<uint8_t> msg_bind_complete() {
    return typed_message('2', Writer{});
}

std::vector<uint8_t> msg_close_complete() {
    return typed_message('3', Writer{});
}

std::vector<uint8_t> msg_no_data() {
    return typed_message('n', Writer{});
}

std::vector<uint8_t> msg_parameter_description(const std::vector<uint32_t>& oids) {
    Writer w;
    w.u16(static_cast<uint16_t>(oids.size()));
    for (uint32_t oid : oids) w.u32(oid);
    return typed_message('t', w);
}

std::vector<uint8_t> msg_portal_suspended() {
    return typed_message('s', Writer{});
}

// ============================================================
// socket 帧
// ============================================================

bool send_message(int fd, const std::vector<uint8_t>& msg) {
    return send_all(fd, msg.data(), msg.size());
}

bool recv_startup(int fd, std::vector<uint8_t>& body) {
    uint8_t lenbuf[4];
    if (!recv_all(fd, lenbuf, 4)) return false;
    uint32_t len = rd_u32(lenbuf);
    if (len < 8 || len > 1000000) return false;
    body.resize(len - 4);
    if (!recv_all(fd, body.data(), len - 4)) return false;
    return true;
}

bool recv_message(int fd, uint8_t& type, std::vector<uint8_t>& body) {
    uint8_t hdr[5];
    if (!recv_all(fd, hdr, 5)) return false;
    type = hdr[0];
    uint32_t len = rd_u32(hdr + 1);
    if (len < 4 || len > 64u * 1024 * 1024) return false;
    body.resize(len - 4);
    if (len > 4 && !recv_all(fd, body.data(), len - 4)) return false;
    return true;
}

} // namespace sqltiny::net::pg
