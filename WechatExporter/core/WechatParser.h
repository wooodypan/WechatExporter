//
//  WechatParser.h
//  WechatExporter
//
//  Created by Matthew on 2020/9/30.
//  Copyright © 2020 Matthew. All rights reserved.
//

#ifndef WechatParser_h
#define WechatParser_h

#include <stdio.h>
#include <regex>
#include <string>
#include <vector>
#include <atomic>
#include <map>
#include "Utils.h"
#include "Downloader.h"
#include "WechatObjects.h"
#include "ExportOption.h"
#include "ITunesParser.h"
#include "MessageParser.h"
#include "Logger.h"

// ============================ 微信的 zstd 字典 ============================
// 背景（很重要，新人先看这段）：
// 微信（WCDB）会把一部分消息体压缩后再存进 Chat_xxx 表，用的是 zstd，而且压缩时用了一份
// "训练字典"。压缩帧头里记着这份字典的编号（DictID，实测 iOS 微信 8.0.x 的消息字典都是 5）。
// 解压必须用同一份字典，否则 zstd 会直接报 `Dictionary mismatch`，内容永远解不出来。
// 这些消息在导出的 JSON 里会变成"[内容不完整] ..."这类兜底文案
// （文案是 WechatCompressedText.h 里的宏，改文案只改那一处）。虽然可以从压缩帧里抠出部分明文片段，
// 但片段是残缺的，群聊发送者前缀（content 开头的 wxid_xxx:）也可能只抠出一半，
// 需要再拿群成员表核对一次才能把 display_name / avatar_src 填对。
//
// 字典怎么来：微信 App 包里有一个 MsgDict.zstd，但它被 AES 加密过（密钥在 App 主二进制里），
// 所以这里不去破解，只提供"加载"能力 —— 把解密后的字典文件放到下面任意一个位置即可生效：
//   1) 环境变量 WECHAT_ZSTD_DICT 指向的文件
//   2) <工作目录>/res/zstd/ 目录下的任意文件（推荐，命名成 wechat_dict_5.bin 之类最好认）
//   3) <工作目录>/zstd/ 目录下的任意文件
// assumedDictId 用于"裸字典"（文件里没有 zstd 字典头，取不到编号）的情况，默认按 5（微信消息字典）登记。
bool LoadWechatZstdDict(const std::string& filePath, unsigned assumedDictId = 0);

// 把 dirPath 目录下的所有普通文件都当字典加载一次，返回成功登记的个数。
size_t LoadWechatZstdDictsFromDirectory(const std::string& dirPath);

// 已经登记好的字典编号列表（用来判断某个 DictID 有没有）。
std::vector<unsigned> GetLoadedWechatZstdDictIds();

// 某个编号的字典是否已经加载。
bool HasWechatZstdDict(unsigned dictId);

// 统计"因为没有字典而解不开"的消息：GetLastMissingZstdDictId 返回最近一次缺的编号（0 表示没缺过），
// GetMissingZstdDictCount 返回累加的消息条数，GetFragmentRecoveredZstdCount 返回其中
// "好歹抠出了明文片段"的条数（用于在日志里区分"只是内容不完整"和"完全看不到内容"），
// GetUnknownDictIdZstdMsgCount 返回其中"压缩帧里压根没写字典编号"的条数
// （微信有一批帧就是不写编号，但仍然需要字典，这类说不出是第几号）。
// 导出结束时用它们给用户一句明确的提示。
unsigned GetLastMissingZstdDictId();
size_t GetMissingZstdDictCount();
size_t GetFragmentRecoveredZstdCount();
size_t GetUnknownDictIdZstdMsgCount();

// ↓ 下面是"一个字面量都抠不到"时的细分类，用来告诉用户**还有没有别的路可走**。
// 两者的差别是决定性的：
//   码表在块里 —— 表就在数据里，只要自己实现一遍霍夫曼解码就能读出来（有救，只是活重）；
//   码表在字典里 —— 表在微信字典里，没有字典就是彻底没戏。
// 实测微信的消息绝大多数是后者，前者约占 2%。
size_t GetHuffmanInBlockZstdMsgCount();
size_t GetHuffmanInDictZstdMsgCount();

// 抠出的片段里"夹着复制指令"的条数。夹着就说明字面量是被切开过的，
// 粘接处可能断开（比如 URL 会被粘成 pydxapp.spdb.com.cAppApp.apk 这种样子），不能当整句读。
size_t GetGluedFragmentZstdCount();

// 还原度：累计还原出的字节数 / 这些消息在帧头里声明的原文总字节数。
// 用来给用户一个"缺的规模有多大"的直观数字，判断值不值得去弄字典。
size_t GetRecoveredZstdBytes();
size_t GetOriginalZstdBytes();

void ResetMissingZstdDictStats();

template<class T>
class FilterBase
{
protected:
    std::string m_path;
    std::string m_pattern;

public:
    bool operator() (const ITunesFile* s1, const T& s2) const    // less
    {
        return !startsWith(s1->relativePath, m_path) && s1->relativePath < m_path;
    }
    bool operator() (const T& s2, const ITunesFile* s1) const    // greater
    {
        return !startsWith(s1->relativePath, m_path) && s1->relativePath > m_path;
    }
    bool operator==(const ITunesFile* s) const
    {
        return startsWith(s->relativePath, m_path) && (s->relativePath.find(m_pattern, m_path.size()) != std::string::npos);
    }
    std::string parse(const ITunesFile* s) const
    {
        if (*this == s)
        {
            return s->relativePath.substr(m_path.size());
        }
        return std::string("");
    }
};

template<class T>
class RegexFilterBase
{
protected:
    std::string m_path;
    std::regex m_pattern;

public:
    bool operator() (const ITunesFile* s1, const T& s2) const    // less
    {
        return !startsWith(s1->relativePath, m_path) && s1->relativePath < m_path;
    }
    bool operator() (const T& s2, const ITunesFile* s1) const    // greater
    {
        return !startsWith(s1->relativePath, m_path) && s1->relativePath > m_path;
    }
    bool operator==(const ITunesFile* s) const
    {
        std::smatch sm;
        return startsWith(s->relativePath, m_path) && std::regex_search(s->relativePath.begin() + m_path.size(), s->relativePath.end(), sm, m_pattern);
    }
    std::string parse(const ITunesFile* s) const
    {
        std::smatch sm;
        if (std::regex_search(s->relativePath.begin() + m_path.size(), s->relativePath.end(), sm, m_pattern))
        {
            return sm[1];
        }
        return std::string("");
    }
};

class MessageDbFilter : public RegexFilterBase<MessageDbFilter>
{
public:
    MessageDbFilter(const std::string& basePath) : RegexFilterBase()
    {
        std::string vpath = basePath;
        std::replace(vpath.begin(), vpath.end(), '\\', '/');
        if (!endsWith(vpath, "/"))
        {
            vpath += "/";
        }
        vpath += "DB/";
        
        m_path = vpath;
        m_pattern = "^(message_[0-9]{1,4}\\.sqlite)$";
    }
};

class UserFolderFilter : public RegexFilterBase<UserFolderFilter>
{
protected:
    std::string m_suffix;
    size_t m_pathLen;
    size_t m_suffixLen;
public:
    UserFolderFilter() : RegexFilterBase()
    {
        m_path = "Documents/";
        // m_pattern = "^([a-zA-Z0-9]{32})$";
        m_suffix = "/DB/MM.sqlite";
        m_pathLen = m_path.length();
        m_suffixLen = m_suffix.length();
    }
    
    bool operator==(const ITunesFile* s) const
    {
        if (/*(s->relativePath.size() != (m_path.size() + 32 + 13)) || */!startsWith(s->relativePath, m_path)|| !endsWith(s->relativePath, m_suffix))
        {
            return false;
        }
        // if (s->relativePath.find('/', m_path.size(), 32) != std::string::npos)
        {
            // return false;
        }
        
        return true;
    }
    
    std::string parse(const ITunesFile* s) const
    {
        return s->relativePath.substr(m_pathLen, s->relativePath.length() - m_pathLen - m_suffixLen);
        // return s->relativePath.substr(m_path.size()) : "";
        // return s->relativePath.size() > 32 ? s->relativePath.substr(m_path.size()) : "";
    }
};

class WechatInfoParser
{
private:
    ITunesDb *m_iTunesDb;
    
public:
    
    WechatInfoParser(ITunesDb *iTunesDb);
    
    bool parse(WechatInfo& wechatInfo);
    
protected:
    bool parsePreferences(WechatInfo& wechatInfo);
};

class SessionCellDataFilter : public FilterBase<SessionCellDataFilter>
{
public:
    SessionCellDataFilter(const std::string& cellDataBasePath, const std::string& cellDataVersion) : FilterBase()
    {
        std::string vpath = cellDataBasePath;
        std::replace(vpath.begin(), vpath.end(), '\\', '/');
        
        m_path = vpath;
        m_pattern = "celldata" + cellDataVersion;    // celldataV7
    }
};

class LoginInfo2Parser
{
private:
    ITunesDb *m_iTunesDb;
    std::string m_error;
    Logger*     m_logger;
    
public:
    LoginInfo2Parser(ITunesDb *iTunesDb, Logger* logger);
    
    bool parse(std::vector<Friend>& users);
    bool parse(const std::string& loginInfo2Path, std::vector<Friend>& users);
    
    std::string getError() const;
    
private:
    int parseUser(const char* data, int length, std::vector<Friend>& users);
    bool parseUserFromFolder(std::vector<Friend>& users);
    bool parseMMSettingsFromMMKV(std::map<std::string, std::pair<std::string, std::string>>& mmsettingFiles);
    
    void debugLog(const std::string& log);
};

class MMSettingInMMappedKVFilter : public FilterBase<MMSettingInMMappedKVFilter>
{
protected:
    std::string m_suffix;
    
public:
    MMSettingInMMappedKVFilter(const std::string& uid) : FilterBase()
    {
        m_pattern = "Documents/MMappedKV/";
        m_path = m_pattern + "mmsetting.archive." + uid;
        m_suffix = ".crc";
    }
    
    MMSettingInMMappedKVFilter() : FilterBase()
    {
        m_pattern = "Documents/MMappedKV/";
        m_path = m_pattern + "mmsetting.archive.";
        m_suffix = ".crc";
    }
    
    std::string getPrefix() const
    {
        return "mmsetting.archive.";
    }
    
    bool operator==(const ITunesFile* s) const
    {
        return startsWith(s->relativePath, m_path) && !endsWith(s->relativePath, m_suffix);
    }
    std::string parse(const ITunesFile* s) const
    {
        if (*this == s)
        {
            return s->relativePath.substr(m_pattern.size());
        }
        return std::string("");
    }
};

class MMSettings
{
protected:
    std::string m_usrName;
    std::string m_wxName;
    std::string m_displayName;
    std::string m_portrait;
    std::string m_portraitHD;
public:
    
    std::string getUsrName() const;
    std::string getWxName() const;      // WeiXin Hao
    std::string getDisplayName() const;
    std::string getPortrait() const;
    std::string getPortraitHD() const;
    
protected:
    void clear();
};

class MMKVParser : public MMSettings
{
private:
    Logger*     m_logger;
    
public:
    MMKVParser(Logger* logger);
    bool parse(const std::string& path, const std::string& crcPath);
    
private:
    void debugLog(const std::string& log);
};

class MMSettingParser : public MMSettings
{
private:
    ITunesDb *m_iTunesDb;

public:
    MMSettingParser(ITunesDb *iTunesDb);
    bool parse(const std::string& usrNameHash);
};

class FriendsParser
{
public:
    FriendsParser(bool detailedInfo = true);
    bool parseWcdb(const std::string& mmPath, Friends& friends);
#ifndef NDEBUG
    void setOutputPath(const std::string& outputPath);
#endif
    
    bool parseFriendTags(ITunesDb *iTunesDb, const std::string& uidHash, std::map<uint64_t, std::string>& tags);
    
    
private:
    bool parseRemark(const void *data, int length, Friend& f);
    bool parseAvatar(const void *data, int length, Friend& f);
    bool parseChatroom(const void *data, int length, Friend& f);
    
private:
    bool m_detailedInfo;
#ifndef NDEBUG
    std::string m_outputPath;
#endif
};

class SessionsParser
{
private:
    ITunesDb        *m_iTunesDb;
    ITunesDb        *m_iTunesDbShare;
    std::string     m_cellDataVersion;
    const Friends&  m_friends;
    bool            m_detailedInfo;
    Logger*         m_logger;

public:
    SessionsParser(ITunesDb *iTunesDb, ITunesDb *iTunesDbShare, const Friends& friends, const std::string& cellDataVersion, Logger* logger, bool detailedInfo = true);
    
    bool parse(const Friend& user, std::vector<Session>& sessions);

private:
    bool parseUniversalSessions(const Friend& user, const std::string& userRoot, std::vector<Session>& sessions);
    bool parseCellData(const std::string& userRoot, Session& session);
    bool parseMessageDbs(const Friend& user, const std::string& userRoot, std::vector<Session>& sessions);
    bool parseMessageDb(const Friend& user, const std::string& mmPath, std::vector<Session>& sessions, std::vector<Session>& deletedSessions);
    
    bool parseSessionsInGroupApp(const std::string& userRoot, std::vector<Session>& sessions);
    
    bool parseDisplayNameFromMembers(const Friend& user, Session& session);
    
    void debugLog(const std::string& log);
};

class SessionParser
{
public:
    class MessageEnumerator
    {
    protected:
        MessageEnumerator(const Session& session, const ExportOption& options, int64_t minId);
        
        friend SessionParser;
    public:
        bool isInvalid() const;
        bool nextMessage(WXMSG& msg);
        
        ~MessageEnumerator();
    private:
        
        void* m_context;
    };
    
private:
    
    ExportOption m_options;
    
public:
    SessionParser(const ExportOption& options);

    MessageEnumerator* buildMsgEnumerator(const Session& session, uint64_t minId);
    static uint32_t calcNumberOfMessages(const Session& session, uint64_t minId);
};


#endif /* WechatParser_h */
