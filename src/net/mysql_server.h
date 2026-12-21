#pragma once

#include "net/mysql_proto.h"
#include "net/server_config.h"
#include <string>

namespace sqltiny::net {

// ServerConfig 定义在 net/server_config.h(与 pg_server 共用)

/// 线程入口:accept 循环
int run_mysql_server(const ServerConfig& cfg);

} // namespace sqltiny::net
