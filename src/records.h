#pragma once

#include <string>
#include <vector>

namespace midkey {

// 一条识别记录：每分钟一条。
struct RecordRow {
    long long id = 0;            // 数据库主键
    long long unixSeconds = 0;   // 该分钟的起始时刻（Unix 秒）
    std::wstring text;           // 这一分钟内识别到的文本
};

// 本地 SQLite 记录库（<数据目录>\records.db）。
// 每分钟一条：同一分钟内的识别文本持续更新同一行，跨分钟后开新行。
class RecordStore {
public:
    RecordStore();
    ~RecordStore();
    RecordStore(const RecordStore&) = delete;
    RecordStore& operator=(const RecordStore&) = delete;

    bool Open(const std::wstring& dbPath, std::wstring* error = nullptr);
    void Close();
    bool IsOpen() const { return db_ != nullptr; }

    // 把 text（这一分钟内新增的文本）写入 unixSeconds 所在的那一分钟；已存在则替换为最新内容。
    bool SaveMinute(long long unixSeconds, const std::wstring& text,
                    std::wstring* error = nullptr);
    // 全部记录，按时间倒序（新的在前）。
    bool List(std::vector<RecordRow>* rows, std::wstring* error = nullptr) const;
    bool Delete(const std::vector<long long>& ids, std::wstring* error = nullptr);
    bool Clear(std::wstring* error = nullptr);

    // ---- 纯函数（供界面与测试使用）----
    // 北京时间（UTC+8）整分钟起点。
    static long long MinuteStart(long long unixSeconds);
    static std::wstring FormatBeijingTime(long long unixSeconds);  // "YYYY-MM-DD HH:MM"
    static std::wstring ExportTxt(const std::vector<RecordRow>& rows, bool withTime);
    static std::string ExportJson(const std::vector<RecordRow>& rows, bool withTime);

private:
    void* db_ = nullptr;  // sqlite3*，避免在头文件里引入 sqlite3.h
};

// 把「累计全文」切成「每分钟新增的文本」。
// 识别引擎给的是从会话开始一直累积的全文，如果每分钟都把全文存一行，相邻两条就会大段重复。
// MinuteSplitter 记住已经归入之前各分钟的文本，之后每次只返回这一分钟新说出来的部分。
class MinuteSplitter {
public:
    // 返回 unixSeconds 所在这一分钟内新增的文本（空 = 这一分钟还没有新内容）。
    std::wstring Update(long long unixSeconds, std::wstring_view fullText);
    void Reset();

private:
    std::wstring committed_;  // 已归入之前各分钟的文本
    std::wstring lastFull_;   // 上一次看到的累计全文
    long long minute_ = 0;    // 当前这一分钟的起点（Unix 秒）
    bool started_ = false;
};

}  // namespace midkey
