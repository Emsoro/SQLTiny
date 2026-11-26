#include "storage/wal_manager.h"
#include "storage/snapshot.h"
#include "catalog/catalog.h"
#include "storage/table.h"
#include "parser/ast.h"
#include <fmt/format.h>
#include <cstdio>
#include <atomic>
#include <algorithm>
#include <cctype>
#include <filesystem>

namespace fs = std::filesystem;
namespace sqltiny {

static bool file_exists(const std::string& p) {
    std::error_code ec;
    return fs::exists(p, ec) && fs::is_regular_file(p, ec);
}

std::string WalManager::safe_db_component(const std::string& db) {
    // 库名来自 SQL 标识符,做保守白名单映射,避免路径穿越/非法文件名。
    std::string out;
    out.reserve(db.size());
    for (unsigned char c : db) {
        if (std::isalnum(c) || c == '_' || c == '-' || c == '.') {
            out.push_back(static_cast<char>(c));
        } else {
            char buf[8];
            std::snprintf(buf, sizeof(buf), "_%02x", c);
            out += buf;
        }
    }
    if (out.empty()) out = "_empty";
    return out;
}

std::string WalManager::snapshot_path() const {
    return data_dir_ + "/sql.data";
}

std::string WalManager::legacy_wal_path() const {
    return data_dir_ + "/sql.wal";
}

std::string WalManager::catalog_wal_path() const {
    return data_dir_ + "/wal/_catalog.wal";
}

std::string WalManager::db_wal_path(const std::string& db) const {
    return data_dir_ + "/wal/" + safe_db_component(db) + ".wal";
}

std::vector<std::string> WalManager::wal_paths() const {
    std::vector<std::string> out;
    std::lock_guard<std::mutex> g(const_cast<std::mutex&>(mu_));
    for (auto& [p, _] : writers_) out.push_back(p);
    std::sort(out.begin(), out.end());
    return out;
}

bool WalManager::is_open() const {
    std::lock_guard<std::mutex> g(const_cast<std::mutex&>(mu_));
    for (auto& [_, w] : writers_)
        if (w && w->is_open()) return true;
    return false;
}

persist::WalWriter* WalManager::get_or_create_writer(const std::string& path) {
    // 调用方持有 mu_
    auto it = writers_.find(path);
    if (it != writers_.end() && it->second && it->second->is_open())
        return it->second.get();
    auto w = std::make_unique<persist::WalWriter>(path);
    if (!w->open()) {
        fmt::print(stderr, "[WAL] failed to open/create file: {}\n", path);
        return nullptr;
    }
    auto* raw = w.get();
    writers_[path] = std::move(w);
    return raw;
}

static bool is_catalog_record(persist::RecordType t) {
    using persist::RecordType;
    return t == RecordType::CreateDatabase || t == RecordType::DropDatabase ||
           t == RecordType::UseDatabase;
}

static bool is_checkpoint_record(persist::RecordType t) {
    using persist::RecordType;
    return t == RecordType::CheckpointStart || t == RecordType::CheckpointEnd ||
           t == RecordType::EndOfFile;
}

persist::WalWriter* WalManager::writer_for(const persist::WalRecord& rec) {
    // 调用方持有 mu_
    if (!per_db_mode_) return get_or_create_writer(legacy_wal_path());
    if (is_catalog_record(rec.type) || is_checkpoint_record(rec.type))
        return get_or_create_writer(catalog_wal_path());

    // 行 DML / 表 DDL 的第一段 payload 都是 db_name
    auto span = std::span<const uint8_t>(rec.payload);
    auto db = persist::codec::decode_string(span);
    if (db && !db->empty()) return get_or_create_writer(db_wal_path(*db));
    return get_or_create_writer(catalog_wal_path());
}

bool WalManager::open(const std::string& data_dir, catalog::Catalog& catalog) {
    data_dir_ = data_dir;
    if (data_dir.empty()) {
        fmt::print(stderr, "[WAL] disabled (no data-dir specified)\n");
        return true;
    }

    std::error_code ec;
    fs::create_directories(data_dir_, ec);

    // 兼容旧格式:已有 sql.wal 且没有 wal/ 目录 -> 单文件模式
    const bool legacy_present = file_exists(legacy_wal_path());
    const bool dir_present = fs::is_directory(data_dir_ + "/wal", ec) && !ec;
    per_db_mode_ = !(legacy_present && !dir_present);

    if (per_db_mode_) {
        if (!get_or_create_writer(catalog_wal_path())) {
            data_dir_.clear();
            return false;
        }
        fmt::print(stderr, "[WAL] per-database files under {}/wal\n", data_dir_);
    } else {
        if (!get_or_create_writer(legacy_wal_path())) {
            data_dir_.clear();
            return false;
        }
        fmt::print(stderr, "[WAL] legacy single-file mode: {}\n", legacy_wal_path());
    }

    bootstrap(catalog);
    return true;
}

void WalManager::bootstrap(catalog::Catalog& catalog) {
    std::string snap_path = snapshot_path();
    persist::WalSnapshot snap(snap_path);
    uint64_t snap_wal_offset = 0;
    int64_t rows_rebuilt = -1;

    if (snap.file_exists() && snap.is_valid()) {
        rows_rebuilt = snap.read_and_rebuild(catalog, &snap_wal_offset);
        if (rows_rebuilt >= 0) {
            fmt::print(stderr, "[Snapshot] rebuilt OK: {} rows (wal_offset={})\n", rows_rebuilt, snap_wal_offset);
            checkpoint_wal_offset_ = snap_wal_offset;
        } else {
            fmt::print(stderr, "[Snapshot] CRC failed, ignoring — replay WAL from scratch\n");
            checkpoint_wal_offset_ = 0;
        }
    } else {
        fmt::print(stderr, "[Snapshot] no snapshot — replay WAL from scratch\n");
        checkpoint_wal_offset_ = 0;
    }

    // 先回放 catalog 文件(建库),再回放各库文件(DDL/DML),
    // 保证 CreateDatabase 先于对应库的 CreateTable。
    std::vector<std::string> paths;
    {
        std::lock_guard<std::mutex> g(mu_);
        for (auto& [p, _] : writers_) paths.push_back(p);
        if (per_db_mode_) {
            // 补齐磁盘上存在但尚未打开 writer 的库 WAL 文件
            std::error_code ecdir;
            if (fs::is_directory(data_dir_ + "/wal", ecdir) && !ecdir) {
                for (const auto& entry : fs::directory_iterator(data_dir_ + "/wal", ecdir)) {
                    if (ecdir) break;
                    auto p = entry.path().string();
                    if (entry.is_regular_file(ecdir) && p.size() >= 4 &&
                        p.substr(p.size() - 4) == ".wal" && p.find("_catalog.wal") == std::string::npos)
                        paths.push_back(p);
                }
            }
        }
    }
    std::sort(paths.begin(), paths.end());
    // catalog 文件优先
    std::string catalog_path = per_db_mode_ ? catalog_wal_path() : legacy_wal_path();
    std::vector<std::string> ordered;
    ordered.push_back(catalog_path);
    for (auto& p : paths) if (p != catalog_path) ordered.push_back(p);

    size_t total = 0;
    bool any_truncated = false;
    for (auto& p : ordered) {
        bool truncated = false;
        size_t applied = replay_file(p, catalog, truncated);
        total += applied;
        any_truncated = any_truncated || truncated;
    }
    fmt::print(stderr, "[WAL] replay done: {} files, {} records applied {}\n",
               ordered.size(), total, any_truncated ? "(truncated)" : "(clean)");
}

bool WalManager::do_checkpoint(catalog::Catalog& catalog) {
    if (!enabled()) return true;
    std::lock_guard<std::mutex> g(mu_);

    // 1. 写全局 snapshot(所有库),截断后 WAL 从 0 开始
    persist::WalSnapshot snap(snapshot_path());
    if (!snap.write(catalog, 0)) return false;

    // 2. 每个 WAL 文件写 EOF 标记并关闭
    std::vector<std::string> paths;
    for (auto& [p, w] : writers_) {
        paths.push_back(p);
        if (w && w->is_open()) {
            persist::WalRecord eof{ persist::RecordType::EndOfFile, 0, {} };
            w->append(eof);
            w->close();
        }
    }

    // 3. 截断所有 WAL 文件并重新打开 writer
    for (auto& p : paths) {
        FILE* fh = std::fopen(p.c_str(), "w+b");
        if (fh) std::fclose(fh);
        auto w = std::make_unique<persist::WalWriter>(p);
        if (!w->open()) return false;
        writers_[p] = std::move(w);
    }

    // 4. snapshot 里的 offset 归零(截断后的 WAL 起点)
    if (!snap.write(catalog, 0)) return false;

    checkpoint_wal_offset_ = 0;
    checkpoint_pending_.store(false);
    fmt::print(stderr, "[WAL] checkpoint done: {} WAL files truncated, snapshot at {}\n",
               paths.size(), snapshot_path());
    return true;
}

void WalManager::close() {
    std::lock_guard<std::mutex> g(mu_);
    if (writers_.empty()) return;
    persist::WalRecord eof{ persist::RecordType::EndOfFile, 0, {} };
    for (auto& [_, w] : writers_) {
        if (w && w->is_open()) {
            w->append(eof);
            w->close();
        }
    }
    fmt::print(stderr, "[WAL] closed cleanly ({} files)\n", writers_.size());
}

// ============ Append helpers ============
static thread_local std::vector<persist::WalRecord>* t_txn_buffer = nullptr;

static bool is_row_dml(persist::RecordType t) {
    using persist::RecordType;
    return t == RecordType::InsertRow || t == RecordType::DeleteRow ||
           t == RecordType::UpdateRow || t == RecordType::AutoIncUpdate;
}

void WalManager::set_thread_txn_buffer(std::vector<persist::WalRecord>* buf) {
    t_txn_buffer = buf;
}

std::vector<persist::WalRecord>* WalManager::thread_txn_buffer() {
    return t_txn_buffer;
}

bool WalManager::append_direct(const persist::WalRecord& rec) {
    // 调用方持有 mu_
    auto* w = writer_for(rec);
    return w && w->append(rec);
}

bool WalManager::flush_txn_buffer(std::vector<persist::WalRecord>& buf) {
    std::lock_guard<std::mutex> g(mu_);
    bool ok = true;
    for (auto& rec : buf) {
        if (!append_direct(rec)) ok = false;
    }
    buf.clear();
    return ok;
}

bool WalManager::append(const persist::WalRecord& rec) {
    // 未提交事务的行 DML 先攒着;DDL/Catalog 记录仍立即写(DDL 不参与事务回滚)
    if (t_txn_buffer && is_row_dml(rec.type)) {
        t_txn_buffer->push_back(rec);
        return true;
    }
    std::lock_guard<std::mutex> g(mu_);
    return append_direct(rec);
}

static persist::WalRecord _mk(persist::RecordType t, std::vector<uint8_t> payload) {
    return persist::WalRecord{ t, 0, std::move(payload) };
}

bool WalManager::append_create_database(const std::string& db) {
    auto p = persist::codec::encode_string(db);
    return append(_mk(persist::RecordType::CreateDatabase, std::move(p)));
}
bool WalManager::append_drop_database(const std::string& db) {
    auto p = persist::codec::encode_string(db);
    return append(_mk(persist::RecordType::DropDatabase, std::move(p)));
}
bool WalManager::append_use_database(const std::string& db) {
    auto p = persist::codec::encode_string(db);
    return append(_mk(persist::RecordType::UseDatabase, std::move(p)));
}
bool WalManager::append_create_table(const std::string& db, const storage::TableDef& def) {
    std::vector<uint8_t> p;
    auto dn = persist::codec::encode_string(db);
    auto tn = persist::codec::encode_table_def(def);
    p.insert(p.end(), dn.begin(), dn.end());
    p.insert(p.end(), tn.begin(), tn.end());
    return append(_mk(persist::RecordType::CreateTable, std::move(p)));
}
bool WalManager::append_drop_table(const std::string& db, const std::string& table) {
    std::vector<uint8_t> p;
    auto dn = persist::codec::encode_string(db);
    auto tn = persist::codec::encode_string(table);
    p.insert(p.end(), dn.begin(), dn.end());
    p.insert(p.end(), tn.begin(), tn.end());
    return append(_mk(persist::RecordType::DropTable, std::move(p)));
}
bool WalManager::append_insert_row(const std::string& db, const std::string& table,
                                   int64_t row_id, const storage::Row& row) {
    std::vector<uint8_t> p;
    auto dn = persist::codec::encode_string(db);
    auto tn = persist::codec::encode_string(table);
    auto rid = persist::codec::encode_u64(static_cast<uint64_t>(row_id));
    auto rowb = persist::codec::encode_row(row);
    p.insert(p.end(), dn.begin(), dn.end());
    p.insert(p.end(), tn.begin(), tn.end());
    p.insert(p.end(), rid.begin(), rid.end());
    p.insert(p.end(), rowb.begin(), rowb.end());
    return append(_mk(persist::RecordType::InsertRow, std::move(p)));
}
bool WalManager::append_delete_row(const std::string& db, const std::string& table,
                                   const storage::Row& pk_values) {
    std::vector<uint8_t> p;
    auto dn = persist::codec::encode_string(db);
    auto tn = persist::codec::encode_string(table);
    auto pk = persist::codec::encode_row(pk_values);
    p.insert(p.end(), dn.begin(), dn.end());
    p.insert(p.end(), tn.begin(), tn.end());
    p.insert(p.end(), pk.begin(), pk.end());
    return append(_mk(persist::RecordType::DeleteRow, std::move(p)));
}
bool WalManager::append_update_row(const std::string& db, const std::string& table,
                                   const storage::Row& pk_values, const storage::Row& new_row) {
    std::vector<uint8_t> p;
    auto dn = persist::codec::encode_string(db);
    auto tn = persist::codec::encode_string(table);
    auto pk = persist::codec::encode_row(pk_values);
    auto nr = persist::codec::encode_row(new_row);
    p.insert(p.end(), dn.begin(), dn.end());
    p.insert(p.end(), tn.begin(), tn.end());
    p.insert(p.end(), pk.begin(), pk.end());
    p.insert(p.end(), nr.begin(), nr.end());
    return append(_mk(persist::RecordType::UpdateRow, std::move(p)));
}
bool WalManager::append_auto_inc_update(const std::string& db, const std::string& table, uint64_t new_cursor) {
    std::vector<uint8_t> p;
    auto dn = persist::codec::encode_string(db);
    auto tn = persist::codec::encode_string(table);
    auto cur = persist::codec::encode_u64(new_cursor);
    p.insert(p.end(), dn.begin(), dn.end());
    p.insert(p.end(), tn.begin(), tn.end());
    p.insert(p.end(), cur.begin(), cur.end());
    return append(_mk(persist::RecordType::AutoIncUpdate, std::move(p)));
}

// ============ Replay ============
size_t WalManager::replay_file(const std::string& path, catalog::Catalog& catalog, bool& out_truncated) {
    out_truncated = false;
    persist::WalReader rd(path);
    if (!rd.open()) {
        // 没有现成 WAL 或格式坏 —— 视为空文件
        return 0;
    }

    rd.seek_to(checkpoint_wal_offset_);
    size_t applied = 0;

    while (true) {
        bool truncated = false;
        auto rec = rd.read_next(&truncated);
        if (truncated) {
            out_truncated = true;
            break;
        }
        if (!rec) break;

        auto buf = std::span<const uint8_t>(rec->payload);

        switch (rec->type) {
            case persist::RecordType::CreateDatabase: {
                auto n = persist::codec::decode_string(buf);
                if (n) catalog.create_database(*n, /*if_not_exists=*/true);
                break;
            }
            case persist::RecordType::DropDatabase: {
                auto n = persist::codec::decode_string(buf);
                if (n) catalog.drop_database(*n, /*if_exists=*/true);
                break;
            }
            case persist::RecordType::UseDatabase: {
                auto n = persist::codec::decode_string(buf);
                if (n) catalog.switch_database(*n);
                break;
            }
            case persist::RecordType::CreateTable: {
                auto dn = persist::codec::decode_string(buf);
                auto tdef = persist::codec::decode_table_def(buf);
                if (dn && tdef) {
                    ast::CreateTableStmt stmt;
                    stmt.if_not_exists = true;  // replay 时幂等
                    stmt.table_name = dn->empty() ? tdef->name : (*dn + "." + tdef->name);
                    stmt.columns = tdef->columns;
                    stmt.primary_key = tdef->primary_key_cols;
                    catalog.create_table(stmt);
                }
                break;
            }
            case persist::RecordType::DropTable: {
                auto dn = persist::codec::decode_string(buf);
                auto tn = persist::codec::decode_string(buf);
                if (dn && tn) {
                    std::string qualified = *dn + "." + *tn;
                    catalog.drop_table(qualified, /*if_exists=*/true);
                }
                break;
            }
            case persist::RecordType::InsertRow: {
                auto dn = persist::codec::decode_string(buf);
                auto tn = persist::codec::decode_string(buf);
                if (!dn || !tn) break;
                uint64_t rid_u64 = persist::codec::decode_u64(buf);
                (void)rid_u64;
                auto row = persist::codec::decode_row(buf);
                if (!row) break;
                auto* tbl = catalog.get_table(*dn + "." + *tn);
                if (tbl) tbl->insert(*row);
                break;
            }
            case persist::RecordType::DeleteRow: {
                auto dn = persist::codec::decode_string(buf);
                auto tn = persist::codec::decode_string(buf);
                auto pk = persist::codec::decode_row(buf);
                if (dn && tn && pk) {
                    auto* tbl = catalog.get_table(*dn + "." + *tn);
                    if (tbl) tbl->delete_by_pk(*pk);
                }
                break;
            }
            case persist::RecordType::UpdateRow: {
                auto dn = persist::codec::decode_string(buf);
                auto tn = persist::codec::decode_string(buf);
                auto pk = persist::codec::decode_row(buf);
                auto nr = persist::codec::decode_row(buf);
                if (dn && tn && pk && nr) {
                    auto* tbl = catalog.get_table(*dn + "." + *tn);
                    if (tbl) {
                        tbl->delete_by_pk(*pk);
                        tbl->insert(*nr);
                    }
                }
                break;
            }
            case persist::RecordType::AutoIncUpdate: {
                auto dn = persist::codec::decode_string(buf);
                auto tn = persist::codec::decode_string(buf);
                if (!dn || !tn) break;
                uint64_t cur = persist::codec::decode_u64(buf);
                auto* tbl = catalog.get_table(*dn + "." + *tn);
                if (tbl) tbl->set_auto_inc_cursor(static_cast<int64_t>(cur));
                break;
            }
            case persist::RecordType::EndOfFile:
                break;
            default:
                break;  // 未知 record type 跳过
        }
        applied++;
    }

    rd.close();
    return applied;
}

} // namespace sqltiny
