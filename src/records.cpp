#include "records.h"

#include "core.h"
#include "sqlite3.h"

#include <algorithm>
#include <cstdio>
#include <cwchar>
#include <mutex>

namespace midkey {
namespace {

// 导出用的 JSON 字符串转义（UTF-8）。
std::string JsonEscape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (const unsigned char ch : s) {
        switch (ch) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            default:
                if (ch < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(ch));
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(ch));
                }
        }
    }
    return out;
}

// 连接句柄只在本类里用，统一加锁，避免与界面线程同时读写。
std::mutex g_sqliteMutex;

}  // namespace

RecordStore::RecordStore() = default;

RecordStore::~RecordStore() { Close(); }

bool RecordStore::Open(const std::wstring& dbPath, std::wstring* error) {
    Close();
    std::lock_guard<std::mutex> lock(g_sqliteMutex);
    sqlite3* db = nullptr;
    const std::string path = Utf8Encode(dbPath);
    const int rc = sqlite3_open_v2(path.c_str(), &db,
                                   SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX,
                                   nullptr);
    if (rc != SQLITE_OK || db == nullptr) {
        std::wstring msg = L"无法打开记录数据库";
        if (db != nullptr) {
            msg += L"：" + Utf8Decode(sqlite3_errmsg(db));
            sqlite3_close(db);
        }
        if (error) *error = msg;
        return false;
    }
    const char* schema =
        "PRAGMA journal_mode=WAL;"
        "CREATE TABLE IF NOT EXISTS records("
        " id INTEGER PRIMARY KEY AUTOINCREMENT,"
        " minute INTEGER NOT NULL UNIQUE,"
        " text TEXT NOT NULL,"
        " updated_at INTEGER NOT NULL);";
    char* errMsg = nullptr;
    if (sqlite3_exec(db, schema, nullptr, nullptr, &errMsg) != SQLITE_OK) {
        if (error) *error = L"无法初始化记录数据库：" + Utf8Decode(errMsg ? errMsg : "unknown");
        sqlite3_free(errMsg);
        sqlite3_close(db);
        return false;
    }
    db_ = db;
    return true;
}

void RecordStore::Close() {
    std::lock_guard<std::mutex> lock(g_sqliteMutex);
    if (db_ != nullptr) {
        sqlite3_close(static_cast<sqlite3*>(db_));
        db_ = nullptr;
    }
}

long long RecordStore::MinuteStart(long long unixSeconds) {
    const long long kBeijingOffset = 8 * 3600;
    const long long local = unixSeconds + kBeijingOffset;
    long long m = local - (local % 60);
    if (local < 0 && local % 60 != 0) m -= 60;
    return m - kBeijingOffset;
}

std::wstring RecordStore::FormatBeijingTime(long long unixSeconds) {
    // 北京时间 = UTC + 8 小时，不受本机时区影响。
    const long long kBeijingOffset = 8 * 3600;
    long long local = unixSeconds + kBeijingOffset;
    long long days = local / 86400;
    long long rem = local % 86400;
    if (rem < 0) {
        rem += 86400;
        --days;
    }
    // Howard Hinnant 的 civil_from_days：把距 1970-01-01 的天数换成公历年月日。
    const long long z = days + 719468;
    const long long era = (z >= 0 ? z : z - 146096) / 146097;
    const long long doe = z - era * 146097;
    const long long yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    long long y = yoe + era * 400;
    const long long doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const long long mp = (5 * doy + 2) / 153;
    const long long d = doy - (153 * mp + 2) / 5 + 1;
    const long long m = mp < 10 ? mp + 3 : mp - 9;
    if (m <= 2) ++y;
    wchar_t buf[32];
    std::swprintf(buf, 32, L"%04lld-%02lld-%02lld %02lld:%02lld", y, m, d, rem / 3600,
                  (rem % 3600) / 60);
    return buf;
}

bool RecordStore::SaveMinute(long long unixSeconds, const std::wstring& text,
                             std::wstring* error) {
    std::lock_guard<std::mutex> lock(g_sqliteMutex);
    if (db_ == nullptr) {
        if (error) *error = L"记录数据库未打开。";
        return false;
    }
    sqlite3* db = static_cast<sqlite3*>(db_);
    const long long minute = MinuteStart(unixSeconds);
    const std::string utf8 = Utf8Encode(text);
    sqlite3_stmt* stmt = nullptr;
    const char* sql =
        "INSERT INTO records(minute, text, updated_at) VALUES(?1, ?2, ?3) "
        "ON CONFLICT(minute) DO UPDATE SET text=excluded.text, updated_at=excluded.updated_at;";
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        if (error) *error = Utf8Decode(sqlite3_errmsg(db));
        return false;
    }
    sqlite3_bind_int64(stmt, 1, minute);
    sqlite3_bind_text(stmt, 2, utf8.c_str(), static_cast<int>(utf8.size()), SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 3, unixSeconds);
    const int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) {
        if (error) *error = Utf8Decode(sqlite3_errmsg(db));
        return false;
    }
    return true;
}

bool RecordStore::List(std::vector<RecordRow>* rows, std::wstring* error) const {
    if (rows) rows->clear();
    std::lock_guard<std::mutex> lock(g_sqliteMutex);
    if (db_ == nullptr) {
        if (error) *error = L"记录数据库未打开。";
        return false;
    }
    sqlite3* db = static_cast<sqlite3*>(db_);
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT id, minute, text FROM records ORDER BY minute DESC, id DESC;",
                           -1, &stmt, nullptr) != SQLITE_OK) {
        if (error) *error = Utf8Decode(sqlite3_errmsg(db));
        return false;
    }
    for (;;) {
        const int rc = sqlite3_step(stmt);
        if (rc == SQLITE_ROW) {
            RecordRow row;
            row.id = sqlite3_column_int64(stmt, 0);
            row.unixSeconds = sqlite3_column_int64(stmt, 1);
            const unsigned char* text = sqlite3_column_text(stmt, 2);
            const int len = sqlite3_column_bytes(stmt, 2);
            if (text != nullptr && len > 0) {
                row.text = Utf8Decode(std::string_view(reinterpret_cast<const char*>(text),
                                                       static_cast<size_t>(len)));
            }
            if (rows) rows->push_back(std::move(row));
        } else if (rc == SQLITE_DONE) {
            break;
        } else {
            if (error) *error = Utf8Decode(sqlite3_errmsg(db));
            sqlite3_finalize(stmt);
            return false;
        }
    }
    sqlite3_finalize(stmt);
    return true;
}

bool RecordStore::Delete(const std::vector<long long>& ids, std::wstring* error) {
    std::lock_guard<std::mutex> lock(g_sqliteMutex);
    if (db_ == nullptr) {
        if (error) *error = L"记录数据库未打开。";
        return false;
    }
    if (ids.empty()) return true;
    sqlite3* db = static_cast<sqlite3*>(db_);
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, "DELETE FROM records WHERE id=?1;", -1, &stmt, nullptr) != SQLITE_OK) {
        if (error) *error = Utf8Decode(sqlite3_errmsg(db));
        return false;
    }
    sqlite3_exec(db, "BEGIN;", nullptr, nullptr, nullptr);
    for (const long long id : ids) {
        sqlite3_reset(stmt);
        sqlite3_bind_int64(stmt, 1, id);
        if (sqlite3_step(stmt) != SQLITE_DONE) {
            if (error) *error = Utf8Decode(sqlite3_errmsg(db));
            sqlite3_finalize(stmt);
            sqlite3_exec(db, "ROLLBACK;", nullptr, nullptr, nullptr);
            return false;
        }
    }
    sqlite3_finalize(stmt);
    sqlite3_exec(db, "COMMIT;", nullptr, nullptr, nullptr);
    return true;
}

bool RecordStore::Clear(std::wstring* error) {
    std::lock_guard<std::mutex> lock(g_sqliteMutex);
    if (db_ == nullptr) {
        if (error) *error = L"记录数据库未打开。";
        return false;
    }
    sqlite3* db = static_cast<sqlite3*>(db_);
    char* errMsg = nullptr;
    if (sqlite3_exec(db, "DELETE FROM records;", nullptr, nullptr, &errMsg) != SQLITE_OK) {
        if (error) *error = Utf8Decode(errMsg ? errMsg : "unknown");
        sqlite3_free(errMsg);
        return false;
    }
    return true;
}

void MinuteSplitter::Reset() {
    committed_.clear();
    lastFull_.clear();
    minute_ = 0;
    started_ = false;
}

std::wstring MinuteSplitter::Update(long long unixSeconds, std::wstring_view fullText) {
    const long long minute = RecordStore::MinuteStart(unixSeconds);
    if (!started_ || minute != minute_) {
        // 新的一分钟：上一次看到的全文全部归入之前的分钟，这一分钟从那之后的内容开始。
        committed_ = lastFull_;
        minute_ = minute;
        started_ = true;
    }
    lastFull_.assign(fullText);
    // 新增部分 = 全文去掉已归入之前各分钟的前缀。引擎偶尔会回改前面的词，
    // 这时前缀对不上，就从分叉点往后算（被改写的旧内容仍留在之前的记录里）。
    size_t common = 0;
    const size_t limit = (std::min)(committed_.size(), fullText.size());
    while (common < limit && committed_[common] == fullText[common]) ++common;
    return std::wstring(fullText.substr(common));
}

std::wstring RecordStore::ExportTxt(const std::vector<RecordRow>& rows, bool withTime) {
    std::wstring out;
    for (const RecordRow& row : rows) {
        if (withTime) out += FormatBeijingTime(row.unixSeconds) + L"\t";
        out += row.text;
        out += L"\r\n";
    }
    return out;
}

std::string RecordStore::ExportJson(const std::vector<RecordRow>& rows, bool withTime) {
    std::string out = "[\n";
    for (size_t i = 0; i < rows.size(); ++i) {
        out += "  {";
        if (withTime) {
            out += "\"time\": \"" + JsonEscape(Utf8Encode(FormatBeijingTime(rows[i].unixSeconds))) +
                   "\", ";
        }
        out += "\"text\": \"" + JsonEscape(Utf8Encode(rows[i].text)) + "\"}";
        if (i + 1 < rows.size()) out += ",";
        out += "\n";
    }
    out += "]\n";
    return out;
}

}  // namespace midkey
