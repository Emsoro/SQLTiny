#pragma once

#include "types/type.h"
#include "types/value.h"
#include "executor/executor.h"
#include <cstdint>
#include <string>
#include <vector>

namespace sqltiny::net::pg {

// ============================================================
// PostgreSQL v3 协议常量
// ============================================================

constexpr int32_t PROTOCOL_VERSION_3_0 = 196608;   // (3 << 16) | 0
constexpr int32_t SSL_REQUEST_CODE     = 80877103; // 1234 5679
constexpr int32_t GSSENC_REQUEST_CODE  = 80877104; // 1234 5680
constexpr int32_t CANCEL_REQUEST_CODE  = 80877102; // 1234 5678

// 类型 OID(只覆盖 SQLTiny 用到的类型)
constexpr uint32_t OID_BOOL        = 16;
constexpr uint32_t OID_BYTEA       = 17;
constexpr uint32_t OID_CHAR        = 18;   // "char" (单字节,DBX 按 i8 读 typtype)
constexpr uint32_t OID_INT8        = 20;
constexpr uint32_t OID_INT2        = 21;
constexpr uint32_t OID_INT4        = 23;
constexpr uint32_t OID_TEXT        = 25;
constexpr uint32_t OID_OID         = 26;
constexpr uint32_t OID_JSON        = 114;
constexpr uint32_t OID_FLOAT4      = 700;
constexpr uint32_t OID_FLOAT8      = 701;
constexpr uint32_t OID_UNKNOWN     = 705;
constexpr uint32_t OID_BPCHAR      = 1042;
constexpr uint32_t OID_VARCHAR     = 1043;
constexpr uint32_t OID_DATE        = 1082;
constexpr uint32_t OID_TIME        = 1083;
constexpr uint32_t OID_TIMESTAMP   = 1114;
constexpr uint32_t OID_TIMESTAMPTZ = 1184;
constexpr uint32_t OID_INTERVAL    = 1186;
constexpr uint32_t OID_NUMERIC     = 1700;
constexpr uint32_t OID_JSONB       = 3802;
// 数组类型 OID(DBeaver/DBX 索引元数据查询需要)
constexpr uint32_t OID_BOOLARRAY   = 1000;  // bool[]
constexpr uint32_t OID_INT2ARRAY   = 1005;  // int2[]
constexpr uint32_t OID_TEXTARRAY   = 1009;  // text[]

/// SqlType -> PG 类型 OID
uint32_t oid_for_type(types::SqlType t);

/// OID 对应的 typlen(-1 变长)
int16_t typlen_for_oid(uint32_t oid);

/// 该类型是否支持 binary 结果/参数编码
bool oid_supports_binary(uint32_t oid);

// ============================================================
// 行描述 / 值编码
// ============================================================

struct FieldDesc {
    std::string name;
    uint32_t type_oid = OID_TEXT;
    int16_t  type_size = -1;
    int32_t  type_modifier = -1;
    int16_t  format = 0;          // 0 = text, 1 = binary
};

/// PG text 格式输出(与 MySQL value_to_text 的差异:bool 用 t/f,bytea 用 \xhex)
std::string format_value_text(const types::Value& v, types::SqlType t);

/// PG binary 格式输出;类型不支持时 ok=false
std::vector<uint8_t> encode_value_binary(const types::Value& v, types::SqlType t, bool& ok);

/// PG epoch(2000-01-01)与公历日期的换算
int64_t days_from_civil(int y, unsigned m, unsigned d);
void    civil_from_days(int64_t z, int& y, unsigned& m, unsigned& d);
constexpr int64_t PG_EPOCH_DAYS_FROM_UNIX = 10957;  // 2000-01-01 - 1970-01-01

// ============================================================
// 消息编码(返回完整字节流:type + len + payload;认证/启动阶段无 type 的消息单独处理)
// ============================================================

std::vector<uint8_t> msg_auth_ok();
std::vector<uint8_t> msg_auth_cleartext_password();
std::vector<uint8_t> msg_parameter_status(const std::string& name, const std::string& value);
std::vector<uint8_t> msg_backend_key_data(int32_t pid, int32_t secret);
std::vector<uint8_t> msg_ready_for_query(char txn_status);
std::vector<uint8_t> msg_error_response(const std::string& sqlstate,
                                        const std::string& message,
                                        const std::string& detail = "",
                                        const std::string& severity = "ERROR");
std::vector<uint8_t> msg_notice_response(const std::string& sqlstate,
                                         const std::string& message,
                                         const std::string& severity = "NOTICE");
std::vector<uint8_t> msg_row_description(const std::vector<FieldDesc>& fields);
std::vector<uint8_t> msg_data_row(const storage::Row& row,
                                  const std::vector<FieldDesc>& fields,
                                  const std::vector<types::SqlType>& types);
std::vector<uint8_t> msg_command_complete(const std::string& tag);
std::vector<uint8_t> msg_empty_query_response();
std::vector<uint8_t> msg_parse_complete();
std::vector<uint8_t> msg_bind_complete();
std::vector<uint8_t> msg_close_complete();
std::vector<uint8_t> msg_no_data();
std::vector<uint8_t> msg_parameter_description(const std::vector<uint32_t>& oids);
std::vector<uint8_t> msg_portal_suspended();

// ============================================================
// socket 帧读写
// ============================================================

/// 发送完整消息(已含 type/len 头)
bool send_message(int fd, const std::vector<uint8_t>& msg);

/// 读取启动阶段无类型消息:body 不含 4 字节长度前缀(即 body[0..3] 是协议码)
bool recv_startup(int fd, std::vector<uint8_t>& body);

/// 读取普通消息:type 为 1 字节消息类型,body 不含 type 与长度字段
bool recv_message(int fd, uint8_t& type, std::vector<uint8_t>& body);

// 大端读写辅助
inline uint16_t rd_u16(const uint8_t* p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}
inline int16_t rd_i16(const uint8_t* p) { return static_cast<int16_t>(rd_u16(p)); }
inline uint32_t rd_u32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}
inline int32_t rd_i32(const uint8_t* p) { return static_cast<int32_t>(rd_u32(p)); }
inline int64_t rd_i64(const uint8_t* p) {
    uint64_t hi = rd_u32(p), lo = rd_u32(p + 4);
    return static_cast<int64_t>((hi << 32) | lo);
}

} // namespace sqltiny::net::pg
