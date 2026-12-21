#pragma once

#include "net/server_config.h"

namespace sqltiny::net {

/// PostgreSQL v3 线协议服务端入口:accept 循环,直到 g_shutdown_requested 置位
int run_pg_server(const ServerConfig& cfg);

} // namespace sqltiny::net
