#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>

namespace sqltiny::net {

/// 对外提供的线协议类型
enum class WireProtocol {
    MySQL,      // 仅 MySQL 协议
    Postgres,   // 仅 PostgreSQL 协议
    Both,       // MySQL + PostgreSQL 同时监听
};

/// 服务端启动配置(由 main.cpp 的命令行参数填充)
struct ServerConfig {
    uint16_t port = 3306;          // 主协议监听端口(mysql:3306 / postgres:5432)
    uint16_t pg_port = 5432;       // Both 模式下 PostgreSQL 监听端口
    std::string user = "root";
    std::string password;          // 开发期留空 = 任意密码都过
    uint32_t thread_count = 4;
    std::string query_log;         // 非空时:每条收到的 SQL 及结果写入该文件(调试用)
    WireProtocol protocol = WireProtocol::MySQL;
};

/// 进程级共享状态:任意协议收到 SIGINT/SIGTERM 或 SHUTDOWN 都会置位,
/// Both 模式下两个 accept 循环据此一起退出。
extern std::atomic<bool> g_shutdown_requested;
extern std::atomic<int>  g_active_connections;

/// 底层 socket 收发(定义在 mysql_proto.cpp)
bool send_all(int fd, const uint8_t* p, size_t n);
bool recv_all(int fd, uint8_t* p, size_t n);

/// 运行期公共辅助(定义在 mysql_server.cpp)
void install_shutdown_handlers();
int  make_listen_socket(uint16_t port, const char* server_label);
void close_fd(int fd);
void graceful_close(int fd);

} // namespace sqltiny::net
