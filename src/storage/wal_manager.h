#pragma once

#include "storage/persist.h"
#include <memory>
#include <string>
#include <mutex>
#include <map>
#include <vector>

namespace sqltiny {

// 前向
namespace catalog { class Catalog; }
namespace storage { class Table; }

/// 持久化层: WAL Writer + Replay
/// 单例挂在 Database 上。线程安全:内部互斥锁。
///
/// v2.2.4 起 WAL 按库分文件存储:
///   <data-dir>/wal/_catalog.wal   库级事件(CREATE/DROP/USE DATABASE)
///   <data-dir>/wal/<db>.wal       该库的 DDL + 行 DML
///   <data-dir>/sql.data           全局快照(覆盖所有库,保持不变)
/// 兼容旧格式:若 <data-dir>/sql.wal 存在且没有 wal/ 目录,退回单文件模式。
class WalManager {
public:
    WalManager() = default;
    ~WalManager() { close(); }

    WalManager(const WalManager&) = delete;
    WalManager& operator=(const WalManager&) = delete;

    /// 打开/创建 WAL 文件并 replay 到 catalog。
    /// data_dir: 数据目录。空字符串表示持久化层禁用(内存模式)。
    /// 返回 true = 成功(或禁用模式直接返回 true)
    bool open(const std::string& data_dir, catalog::Catalog& catalog);

    /// 优雅关闭:每个 WAL 文件写 EndOfFile record,fflush,close
    void close();
    bool is_open() const;
    bool enabled() const { return !data_dir_.empty(); }

    /// 当前是否按库分文件(测试/诊断用);false = 兼容旧单文件模式
    bool per_db_mode() const { return per_db_mode_; }
    /// 已打开/已知的所有 WAL 文件路径
    std::vector<std::string> wal_paths() const;
    std::string catalog_wal_path() const;
    std::string db_wal_path(const std::string& db) const;
    std::string legacy_wal_path() const;

    // ============ SCN 分配 (M5.6 MVCC) ============
    uint64_t next_scn() { return scn_counter_.fetch_add(1) + 1; }
    uint64_t current_scn() const { return scn_counter_.load(); }
    void set_scn_counter(uint64_t v) { scn_counter_.store(v); }  // snapshot replay 恢复

    // ============ Append helpers(Executor/Table 调用) ============

    // Catalog
    bool append_create_database(const std::string& db_name);
    bool append_drop_database(const std::string& db_name);
    bool append_use_database(const std::string& db_name);

    // Table DDL (TableDef 完整序列化)
    bool append_create_table(const std::string& db_name, const storage::TableDef& def);
    bool append_drop_table(const std::string& db_name, const std::string& table_name);

    // Row DML
    bool append_insert_row(const std::string& db_name, const std::string& table_name,
                           int64_t row_id, const storage::Row& row);
    bool append_delete_row(const std::string& db_name, const std::string& table_name,
                           const storage::Row& pk_values);
    bool append_update_row(const std::string& db_name, const std::string& table_name,
                           const storage::Row& pk_values, const storage::Row& new_row);

    // 内部状态
    bool append_auto_inc_update(const std::string& db_name, const std::string& table_name, uint64_t new_cursor);

    // 通用 append(上面的 helper 最终都走这里)
    bool append(const persist::WalRecord& rec);

    // ============ 事务级 WAL 缓冲 (M6) ============
    static void set_thread_txn_buffer(std::vector<persist::WalRecord>* buf);
    static std::vector<persist::WalRecord>* thread_txn_buffer();
    /// 把指定事务缓冲整体落盘(按每条 record 的库名分发到对应 WAL 文件)
    bool flush_txn_buffer(std::vector<persist::WalRecord>& buf);

    // ============ Checkpoint (M5.5) ============
    /// 同步 checkpoint:写全局 snapshot + 所有 WAL 文件截断
    bool do_checkpoint(catalog::Catalog& catalog);
    void request_checkpoint() { checkpoint_pending_.store(true); }
    bool checkpoint_pending() const { return checkpoint_pending_.load(); }

private:
    std::string data_dir_;
    bool per_db_mode_ = true;

    /// key = WAL 文件完整路径;value = 对应 writer
    std::map<std::string, std::unique_ptr<persist::WalWriter>> writers_;
    std::mutex mu_;       // 保护 writers_ 及所有 append
    std::atomic<bool> checkpoint_pending_{false};
    std::atomic<uint64_t> scn_counter_{0};

    std::string snapshot_path() const;

    /// 上一次 checkpoint 时 WAL 的偏移 —— replay 从这里之后开始
    uint64_t checkpoint_wal_offset_ = 0;

    /// 启动时:先读 snapshot,再 replay 所有 WAL 文件
    void bootstrap(catalog::Catalog& catalog);
    /// 回放单个 WAL 文件到 catalog
    size_t replay_file(const std::string& path, catalog::Catalog& catalog, bool& out_truncated);

    /// 调用方持有 mu_:按 record 类型/库名取(必要时创建)目标 writer
    persist::WalWriter* writer_for(const persist::WalRecord& rec);
    /// 调用方持有 mu_:获取或创建指定路径的 writer
    persist::WalWriter* get_or_create_writer(const std::string& path);
    /// 调用方持有 mu_:不经过事务缓冲,直接分发一条记录
    bool append_direct(const persist::WalRecord& rec);

    /// 将库名映射为安全的文件名片段
    static std::string safe_db_component(const std::string& db);
};

} // namespace sqltiny
