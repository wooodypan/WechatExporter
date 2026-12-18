//
//  Exporter.cpp
//  WechatExporter
//
//  Created by Matthew on 2020/9/30.
//  Copyright © 2020 Matthew. All rights reserved.
//

#include "Exporter.h"
#include <json/json.h>
#ifdef USING_DOWNLOADER
#include "Downloader.h"
#else
#include "AsyncTask.h"
#endif
#include "TaskManager.h"
#include "WechatParser.h"
// 缺字典时的兜底文案（标记 / 占位）定义在这里，导出结束的提示里要原样引用，避免两边写岔
#include "WechatCompressedText.h"
#include "ExportContext.h"
#ifdef _WIN32
#include <winsock.h>
#endif


#define USING_NEW_TEMPLATE 1

#ifndef NDEBUG
static const size_t PAGE_SIZE = 100;
#else
static const size_t PAGE_SIZE = 1000;
#endif

namespace
{

std::string getTemplateValue(const TemplateValues& tv, const std::string& key)
{
    const std::map<std::string, std::string>& values = tv.getValues();
    auto it = values.find(key);
    return it == values.cend() ? "" : it->second;
}

std::string getTemplateValue(const std::vector<TemplateValues>& tvs, const std::string& key)
{
    for (auto it = tvs.cbegin(); it != tvs.cend(); ++it)
    {
        std::string value = getTemplateValue(*it, key);
        if (!value.empty())
        {
            return value;
        }
    }
    return "";
}

bool isRemotePath(const std::string& path)
{
    return startsWith(path, "http://") || startsWith(path, "https://");
}

std::string normalizeJsonText(const std::string& text)
{
    if (text.empty())
    {
        return text;
    }
    
    std::string normalized = text;
    static const std::vector<std::pair<std::string, std::string>> replaces = {
        {"<br />", "\n"},
        {"<br/>", "\n"},
        {"<br>", "\n"}
    };
    replaceAll(normalized, replaces);
    return normalized;
}

std::string getFileNameFromPath(const std::string& path)
{
    if (path.empty())
    {
        return "";
    }
    
    std::string::size_type pos = path.find_last_of("/\\");
    return (pos == std::string::npos) ? path : path.substr(pos + 1);
}

Json::Value buildJsonMessage(const Friend& user, const Session& session, const WXMSG& msg, const std::vector<TemplateValues>& assetTvs, const std::vector<TemplateValues>& textTvs)
{
    Json::Value item(Json::objectValue);

    const TemplateValues* primaryAsset = assetTvs.empty() ? NULL : &assetTvs.front();
    const TemplateValues* primaryText = textTvs.empty() ? primaryAsset : &textTvs.front();

    std::string displayName = primaryText == NULL ? "" : getTemplateValue(*primaryText, "%%NAME%%");
    if (displayName.empty() && primaryAsset != NULL)
    {
        displayName = getTemplateValue(*primaryAsset, "%%NAME%%");
    }
    if (displayName.empty())
    {
        if (msg.des == 0)
        {
            displayName = user.getDisplayName();
        }
        else if (!session.isChatroom())
        {
            displayName = session.getDisplayName();
        }
        else
        {
            // 群聊里"别人发的消息"：
            //   - msg.des != 0 且会话是群聊，上面两种兜底都不适用；
            //   - 正常情况下 %%NAME%% 是发送者昵称，但消息体若是被微信用 zstd 字典压缩存储、
            //     本机又没有那份字典（MsgDict），连发送者 wxid 都抠不出来，%%NAME%% 会是空串。
            // 这里给个占位名，保证 JSON 里的 display_name 永远不是空字符串。
            // （占位文案定义在 MessageParser.cpp 的 UNKNOWN_CHATROOM_MEMBER）
            displayName = "群成员";
        }
    }

    std::string avatarSrc = primaryAsset == NULL ? "" : getTemplateValue(*primaryAsset, "%%AVATAR%%");
    if (avatarSrc.empty() && primaryText != NULL)
    {
        avatarSrc = getTemplateValue(*primaryText, "%%AVATAR%%");
    }
    if (avatarSrc.empty())
    {
        // 同上：拿不到发送者头像时退回默认头像的路径（exportSession 已把这张图拷到输出目录），
        // 保证 avatar_src 不是空串，前端不会出现"有名字没头像"的空洞。
        avatarSrc = "Files/Portrait/DefaultAvatar.png";
    }

    std::string text = getTemplateValue(textTvs, "%%MESSAGE%%");
    if (text.empty())
    {
        text = getTemplateValue(textTvs, "%%SHARINGTITLE%%");
    }
    if (text.empty())
    {
        text = getTemplateValue(textTvs, "%%CARDNAME%%");
    }
    if (text.empty())
    {
        text = getTemplateValue(textTvs, "%%REFERMSG%%");
    }
    if (text.empty())
    {
        text = msg.content;
    }
    else
    {
        text = normalizeJsonText(text);
    }

    std::string title = getTemplateValue(textTvs, "%%SHARINGTITLE%%");
    if (title.empty())
    {
        title = getTemplateValue(textTvs, "%%CARDNAME%%");
    }
    if (title.empty())
    {
        title = getTemplateValue(assetTvs, "%%SHARINGTITLE%%");
    }
    if (title.empty())
    {
        title = getTemplateValue(assetTvs, "%%CARDNAME%%");
    }
    if (!title.empty())
    {
        title = normalizeJsonText(title);
    }

    std::string desc = getTemplateValue(textTvs, "%%MESSAGE%%");
    if (desc.empty())
    {
        desc = getTemplateValue(textTvs, "%%REFERMSG%%");
    }
    if (desc.empty())
    {
        desc = getTemplateValue(assetTvs, "%%MESSAGE%%");
    }
    if (desc.empty())
    {
        desc = getTemplateValue(assetTvs, "%%REFERMSG%%");
    }
    if (!desc.empty())
    {
        desc = normalizeJsonText(desc);
    }

    std::string path = getTemplateValue(assetTvs, "%%IMGPATH%%");
    if (path.empty())
    {
        path = getTemplateValue(assetTvs, "%%VIDEOPATH%%");
    }
    if (path.empty())
    {
        path = getTemplateValue(assetTvs, "%%AUDIOPATH%%");
    }
    if (path.empty())
    {
        path = getTemplateValue(assetTvs, "%%CHANNELTHUMBPATH%%");
    }
    if (path.empty())
    {
        path = getTemplateValue(assetTvs, "%%IMGTHUMBPATH%%");
    }
    if (path.empty())
    {
        std::string sharingUrl = getTemplateValue(assetTvs, "%%SHARINGURL%%");
        if (!isRemotePath(sharingUrl))
        {
            path = sharingUrl;
        }
    }
    if (path.empty())
    {
        std::string sharingImgPath = getTemplateValue(assetTvs, "%%SHARINGIMGPATH%%");
        if (!isRemotePath(sharingImgPath))
        {
            path = sharingImgPath;
        }
    }
    if (path.empty())
    {
        std::string emojiPath = getTemplateValue(assetTvs, "%%EMOJIPATH%%");
        if (!isRemotePath(emojiPath))
        {
            path = emojiPath;
        }
    }
    if (path.empty())
    {
        std::string cardImgPath = getTemplateValue(assetTvs, "%%CARDIMGPATH%%");
        if (!isRemotePath(cardImgPath))
        {
            path = cardImgPath;
        }
    }

    std::string url = getTemplateValue(assetTvs, "%%SHARINGURL%%");
    if (!isRemotePath(url))
    {
        url.clear();
        std::string sharingImgPath = getTemplateValue(assetTvs, "%%SHARINGIMGPATH%%");
        if (isRemotePath(sharingImgPath))
        {
            url = sharingImgPath;
        }
        else
        {
            std::string channelUrl = getTemplateValue(assetTvs, "%%CHANNELURL%%");
            if (!channelUrl.empty())
            {
                url = channelUrl;
            }
        }
    }
    if (url.empty())
    {
        std::string rawEmojiPath = getTemplateValue(assetTvs, "%%RAWEMOJIPATH%%");
        if (isRemotePath(rawEmojiPath))
        {
            url = rawEmojiPath;
        }
    }
    if (url.empty())
    {
        std::string emojiPath = getTemplateValue(assetTvs, "%%EMOJIPATH%%");
        if (isRemotePath(emojiPath))
        {
            url = emojiPath;
        }
    }

    std::string fileName = getFileNameFromPath(path);

    item["type"] = msg.type;
    // type=49 只是"APPMSG 大类"，真正的子类型在 XML 的 <appmsg><type> 里：
    // 2000 转账 / 2001 红包 / 2003 红包封面 / 5 链接 / 6 文件 / 57 引用 ...
    // MessageParser 会把它写进 %%APPTYPE%%（数字）和 %%APPTYPENAME%%（可读名字）。
    // 非 49 消息没有这两个值，字段就不出现，不改变原有 JSON 结构。
    std::string appType = getTemplateValue(textTvs, "%%APPTYPE%%");
    if (!appType.empty())
    {
        item["app_type"] = std::atoi(appType.c_str());
        std::string appTypeName = getTemplateValue(textTvs, "%%APPTYPENAME%%");
        if (!appTypeName.empty())
        {
            item["app_type_name"] = appTypeName;
        }
    }
    //你撤回了一条消息10000,撤回消息是notice type10002，没下载的图片是thumb，语音是audio, 图片type是3,视频是43
//    item["template_name"] = primaryAsset == NULL ? "" : primaryAsset->getName();
    item["is_send"] = msg.des == 0;
    item["timestamp"] = Json::Value(static_cast<int64_t>(msg.createTime));
    item["server_id"] = msg.msgSvrId > 0 ? std::to_string(msg.msgSvrId) : msg.msgId;
//    item["msg_id"] = msg.msgId;
//    item["local_id"] = Json::Value(static_cast<int64_t>(msg.msgIdValue));
//    item["status"] = msg.status;
//    item["table_version"] = msg.tableVersion;
    item["display_name"] = displayName;
    item["avatar_src"] = avatarSrc;
    item["text"] = text;
//    item["session_usr_name"] = session.getUsrName();
//    item["session_display_name"] = session.getDisplayName();
//    item["account_usr_name"] = user.getUsrName();
//    item["account_display_name"] = user.getDisplayName();
//    if (text != msg.content) {
//        item["raw_content"] = msg.content;
//        printf("raw_content");
//    }
    if (!desc.empty() && text != desc) {
        item["desc"] = desc;
        printf("desc");
    }
    if (!title.empty())
    {
        item["title"] = title;
    }
    if (!path.empty())
    {
        item["path"] = path;
    }
    if (!fileName.empty())
    {
        item["file_name"] = fileName;
    }
    if (!url.empty())
    {
        item["url"] = url;
    }

    return item;
}

}

Exporter::Exporter(const std::string& workDir, const std::string& backup, const std::string& output, Logger* logger, PdfConverter* pdfConverter)
{
    m_running = false;
    m_iTunesDb = NULL;
    m_iTunesDbShare = NULL;
    m_workDir = workDir;
    m_backup = backup;
    m_output = output;
    m_logger = logger;
    m_pdfConverter = pdfConverter;
    m_notifier = NULL;
    m_cancelled = false;
    m_options = 0;
    // m_filterByName = false;
    m_extName = "html";
    m_templatesName = "templates";
    m_exportContext = NULL;

    // 字典压缩的消息（WCDB + zstd，帧里带 DictID）只有拿到微信那份字典才能解开，
    // 微信官方不提供，所以这里支持几种"用户把解密后的字典丢进来就能用"的方式：
    //   1) 环境变量 WECHAT_ZSTD_DICT 指向字典文件
    //   2) <工作目录>/res/zstd/  （推荐，改完代码/重新打包都不会丢）
    //   3) <工作目录>/zstd/ 和 <工作目录>/dict/
    ResetMissingZstdDictStats();
    const char* dictPath = getenv("WECHAT_ZSTD_DICT");
    if (dictPath != NULL && dictPath[0] != '\0')
    {
        LoadWechatZstdDict(dictPath);
    }

    const char* dictDirs[] = { "res/zstd", "res/Zstd", "zstd", "dict" };
    for (size_t i = 0; i < sizeof(dictDirs) / sizeof(dictDirs[0]); ++i)
    {
        LoadWechatZstdDictsFromDirectory(combinePath(workDir, dictDirs[i]));
    }
}

Exporter::~Exporter()
{
    if (NULL != m_exportContext)
    {
        delete m_exportContext;
        m_exportContext = NULL;
    }
    releaseITunes();
    m_logger = NULL;
    m_notifier = NULL;
}

void Exporter::initializeExporter()
{
    // Disable Memory Stats in sqlite
    sqlite3_config(SQLITE_CONFIG_MEMSTATUS, 0);
#ifdef USING_DOWNLOADER
    Downloader::initialize();
#else
    DownloadTask::initialize();
#endif
}

void Exporter::uninitializeExporter()
{
#ifdef USING_DOWNLOADER
    Downloader::uninitialize();
#else
    DownloadTask::uninitialize();
#endif
}

void Exporter::setOptions(const ExportOption& options)
{
    m_options = options;
}

/*
void Exporter::includesSubscription()
{
    m_options.includesSubscription();
}
*/

bool Exporter::hasDebugLogs() const
{
    return m_options.isOutputtingDebugLogs();
}

bool Exporter::isSubscriptionIncluded() const
{
    return m_options.isIncludingSubscription();
}

bool Exporter::hasPreviousExporting(const std::string& outputDir, uint64_t& options, std::string& exportTime, std::string& version)
{
    std::string fileName = combinePath(outputDir, WXEXP_DATA_FOLDER, WXEXP_DATA_FILE);
    if (!existsFile(fileName))
    {
        return false;
    }
    
    ExportContext context;
    if (!loadExportContext(fileName, &context))
    {
        return false;
    }
    
    options = context.getOptions();
	version = context.getVersion();
    std::time_t ts = context.getExportTime();
    std::tm * ptm = std::localtime(&ts);
    char buffer[32];
	std::strftime(buffer, 32, "%Y-%m-%d %H:%M", ptm);
    
    exportTime = buffer;
    
    return true;
}

bool Exporter::loadExportContext(const std::string& contextFile, ExportContext *context)
{
    std::string contents = readFile(contextFile);
    if (contents.empty())
    {
        return false;
    }

    if (!context->unserialize(contents) || context->getNumberOfSessions() == 0)
    {
        return false;
    }
    
    return true;
}

void Exporter::setNotifier(ExportNotifier *notifier)
{
    m_notifier = notifier;
}

bool Exporter::isRunning() const
{
    return m_running;
}

void Exporter::cancel()
{
    m_cancelled = true;
}

void Exporter::waitForComplition()
{
    if (!isRunning())
    {
        return;
    }

    m_thread.join();
}

void Exporter::setExtName(const std::string& extName)
{
    m_extName = extName;
}

void Exporter::setTemplatesName(const std::string& templatesName)
{
    m_templatesName = templatesName;
}

void Exporter::setLanguageCode(const std::string& languageCode)
{
    m_languageCode = languageCode;
}

void Exporter::filterUsersAndSessions(const std::map<std::string, std::map<std::string, void *>>& usersAndSessions)
{
    m_usersAndSessionsFilter = usersAndSessions;
}

bool Exporter::run()
{
    if (isRunning() || m_thread.joinable())
    {
        m_logger->write(m_resManager.getLocaleString("Previous task has not completed."));
        
        return false;
    }

    if (!existsDirectory(m_output))
    {
        m_logger->write(formatString(m_resManager.getLocaleString("Can't access output directory: %s"), m_output.c_str()));
        return false;
    }
    
    m_running = true;

    std::thread th(&Exporter::runImpl, this);
    m_thread.swap(th);

    return true;
}

bool Exporter::loadUsersAndSessions()
{
    m_usersAndSessions.clear();
    
    m_resManager.initLocaleResource(m_workDir, m_languageCode);

    if (!loadITunes(false))
    {
        m_logger->write(formatString(m_resManager.getLocaleString("Failed to parse the backup data of iTunes in the directory: %s"), m_backup.c_str()));
        notifyComplete();
        return false;
    }
    m_logger->debug("ITunes Database loaded.");
    
    WechatInfoParser wechatInfoParser(m_iTunesDb);
    if (wechatInfoParser.parse(m_wechatInfo))
    {
        m_logger->write(formatString(m_resManager.getLocaleString("iTunes Version: %s, iOS Version: %s, WeChat Version: %s"), m_iTunesDb->getVersion().c_str(), m_iTunesDb->getIOSVersion().c_str(), m_wechatInfo.getShortVersion().c_str()));
    }
    
    std::vector<Friend> users;
    
    LoginInfo2Parser loginInfo2Parser(m_iTunesDb, hasDebugLogs() ? m_logger : NULL);
    if (!loginInfo2Parser.parse(users))
    {
        if (hasDebugLogs())
        {
            m_logger->debug(loginInfo2Parser.getError());
        }
        return false;
    }

    m_logger->debug("WeChat Users loaded.");
    m_usersAndSessions.reserve(users.size()); // Avoid re-allocation and causing the pointer changed
    for (std::vector<Friend>::const_iterator it = users.cbegin(); it != users.cend(); ++it)
    {
        std::vector<std::pair<Friend, std::vector<Session>>>::iterator it2 = m_usersAndSessions.emplace(m_usersAndSessions.cend(), std::pair<Friend, std::vector<Session>>(*it, std::vector<Session>()));
        Friends friends;
        loadUserFriendsAndSessions(it2->first, friends, it2->second, false);
    }

    return true;
}

void Exporter::swapUsersAndSessions(std::vector<std::pair<Friend, std::vector<Session>>>& usersAndSessions)
{
    usersAndSessions.swap(m_usersAndSessions);
}

bool Exporter::runImpl()
{
#if !defined(NDEBUG) || defined(DBG_PERF)
    setThreadName("exp");
#endif
    time_t startTime;
    std::time(&startTime);
    notifyStart();
    
#if !defined(NDEBUG) || defined(DBG_PERF)
    makeDirectory(combinePath(m_output, "dbg"));
#endif
    
    if (!m_resManager.initResources(m_workDir, m_languageCode, m_templatesName))
    {
        m_logger->write(formatString("Failed to load resources in %s.", m_workDir.c_str()));

        if (hasDebugLogs())
        {
            std::string emptyTemplates = m_resManager.checkEmptyTemplates();
            if (!emptyTemplates.empty())
            {
                m_logger->write("Empty template: " + emptyTemplates);
            }
        }
    }

    m_logger->write(formatString(m_resManager.getLocaleString("iTunes Backup: %s"), m_backup.c_str()));

    // 先报告字典加载情况：群聊里"别人发的"图片/表情/链接等消息是被 zstd + 微信自带字典压缩存的，
    // 没有那份字典就解不开。把手上已有的字典编号打出来，方便排查为什么有些消息是空的。
    std::vector<unsigned> loadedDictIds = GetLoadedWechatZstdDictIds();
    if (loadedDictIds.empty())
    {
        m_logger->debug("No WeChat zstd dictionary loaded. Dictionary-compressed messages cannot be decompressed.");
    }
    else
    {
        std::ostringstream dictIdStream;
        for (size_t i = 0; i < loadedDictIds.size(); ++i)
        {
            if (i > 0)
            {
                dictIdStream << ", ";
            }
            dictIdStream << loadedDictIds[i];
        }
        m_logger->debug("WeChat zstd dictionary loaded: DictID " + dictIdStream.str());
    }

    if (!loadITunes())
    {
        m_logger->write(formatString(m_resManager.getLocaleString("Failed to parse the backup data of iTunes in the directory: %s"), m_backup.c_str()));
        notifyComplete();
        return false;
    }
    m_logger->debug("ITunes Database loaded.");
    
    WechatInfoParser wechatInfoParser(m_iTunesDb);
    if (wechatInfoParser.parse(m_wechatInfo))
    {
        m_logger->write(formatString(m_resManager.getLocaleString("iTunes Version: %s, WeChat Version: %s"), m_iTunesDb->getVersion().c_str(), m_wechatInfo.getShortVersion().c_str()));
    }

    m_logger->write(m_resManager.getLocaleString("Finding WeChat accounts..."));

    std::vector<Friend> users;

    LoginInfo2Parser loginInfo2Parser(m_iTunesDb, hasDebugLogs() ? m_logger : NULL);
    if (!loginInfo2Parser.parse(users))
    {
        m_logger->write(m_resManager.getLocaleString("Failed to find WeChat account."));
        if (hasDebugLogs())
        {
            m_logger->debug(loginInfo2Parser.getError());
        }
        notifyComplete();
        return false;
    }

    m_logger->write(formatString(m_resManager.getLocaleString("%d WeChat account(s) found."), (int)(users.size())));

    // if (m_options.isIncrementalExporting())
    {
        std::string path = combinePath(m_output, WXEXP_DATA_FOLDER);
        makeDirectory(path);
    }
    if (NULL == m_exportContext)
    {
        m_exportContext = new ExportContext();
    }
    uint64_t orgOptions = m_options;
    std::string contextFileName = combinePath(m_output, WXEXP_DATA_FOLDER, WXEXP_DATA_FILE);
    if ((m_options.isIncrementalExporting()) && loadExportContext(contextFileName, m_exportContext))
    {
        // Use the previous options
        m_options = m_exportContext->getOptions();
        m_options.setIncrementalExporting(true);
        m_logger->write(m_resManager.getLocaleString("Incremental Exporting"));
    }
    else
    {
        // If there is no export context, save current options
        m_exportContext->setOptions(m_options);
    }
    
    std::string htmlBody;

    std::set<std::string> userFileNames;
    for (std::vector<Friend>::iterator it = users.begin(); it != users.end(); ++it)
    {
        if (m_cancelled)
        {
            break;
        }
        
        if (!m_usersAndSessionsFilter.empty())
        {
            const std::string& nameForFilter = m_options.isFilteredByName() ? it->getDisplayName() : it->getUsrName();
            if (m_usersAndSessionsFilter.find(nameForFilter) == m_usersAndSessionsFilter.cend())
            {
                continue;
            }
        }
        
        if (!buildFileNameForUser(*it, userFileNames))
        {
            m_logger->write(formatString(m_resManager.getLocaleString("Can't build directory name for user: %s. Skip it."), it->getUsrName().c_str()));
            continue;
        }

        std::string userOutputPath;
        exportUser(*it, userOutputPath);
        
        if (!m_options.isJsonMode())
        {
        std::string userItem = m_resManager.getTemplate("listitem");
        replaceAll(userItem, "%%ITEMPICPATH%%", userOutputPath + "/Portrait/" + it->getLocalPortrait());
        if (!m_options.isTextMode())
        {
            replaceAll(userItem, "%%ITEMLINK%%", encodeUrl(it->getOutputFileName()) + "/index." + m_extName);
            replaceAll(userItem, "%%ITEMTEXT%%", safeHTML(it->getDisplayName()));
        }
        else
        {
            replaceAll(userItem, "%%ITEMLINK%%", it->getOutputFileName() + "/index." + m_extName);
            replaceAll(userItem, "%%ITEMTEXT%%", it->getDisplayName());
        }
        
        htmlBody += userItem;
        }
    }
    
    std::string fileName;
    if (!m_options.isJsonMode())
    {
        fileName = combinePath(m_output, "index." + m_extName);

    std::string html = m_resManager.getTemplate("listframe");
    
    replaceAll(html, "%%USERNAME%%", "");
    replaceAll(html, "%%TBODY%%", htmlBody);
    
    writeFile(fileName, html);
    }
    
    m_options = orgOptions;
    if (m_exportContext->getNumberOfSessions() > 0)
    {
        m_exportContext->refreshExportTime();
        fileName = combinePath(m_output, WXEXP_DATA_FOLDER, WXEXP_DATA_FILE);
        writeFile(fileName, m_exportContext->serialize());
    }
    
    delete m_exportContext;
    m_exportContext = NULL;
    
    time_t endTime = 0;
    std::time(&endTime);
    int seconds = static_cast<int>(difftime(endTime, startTime));

    // 如果有消息因为"缺微信的 zstd 字典"而解不开，这里给一句明确的交代。
    // 否则用户只会看到一堆"内容不完整/内容无法还原"的占位文案，不知道病根在哪。
    if (GetMissingZstdDictCount() > 0)
    {
        const size_t fragmentCount = GetFragmentRecoveredZstdCount();
        const size_t unknownIdCount = GetUnknownDictIdZstdMsgCount();
        const unsigned lastDictId = GetLastMissingZstdDictId();
        const size_t noFragmentCount = GetMissingZstdDictCount() - fragmentCount;

        std::ostringstream warning;
        warning << "有 " << GetMissingZstdDictCount() << " 条消息没能完整解压：微信把它们用 zstd + 自带字典压缩后存储，"
                << "解压时必须用微信那份 MsgDict、而本机没有。";

        if (lastDictId != 0)
        {
            warning << "压缩帧里写的字典编号是 " << lastDictId << "。";
            if (unknownIdCount > 0)
            {
                // 微信有一批帧头里就是不写编号，这类说不出是第几号，单独提一句免得用户以为统计不准
                warning << "另外还有 " << unknownIdCount << " 条的帧头里根本没写编号（同样需要字典）。";
            }
        }
        else
        {
            warning << "这些帧的帧头里没写字典编号（微信有一批帧就是这样），但它们同样需要字典才能解开。";
        }

        if (fragmentCount > 0)
        {
            // 压缩帧里"原样输出"的那部分字节（字面量）不依赖字典，我们已经把它们抠出来了，
            // 所以这部分消息虽然不完整，但至少能看到大概内容。
            const size_t recovered = GetRecoveredZstdBytes();
            const size_t original = GetOriginalZstdBytes();
            warning << "其中 " << fragmentCount << " 条至少还原出了明文片段（正文前缀是 \"" << WECHAT_COMPRESSED_FRAGMENT_MARKER << "\"";
            if (original > 0)
            {
                warning << "，累计还原 " << recovered << " / " << original << " 字节，约 "
                        << (recovered * 100 / original) << "%";
            }
            warning << "）。";

            if (GetGluedFragmentZstdCount() > 0)
            {
                // 这句话很重要：字面量不是连续的一整段原文，而是被"去别处抄"的指令切开的好几段
                // 粘在一起的。比如一条 URL 会被粘成 "pydxapp.spdb.com.cAppApp.apk" 那种样子。
                // 不提醒的话用户会直接把残片当原文读，反而被误导。
                warning << "注意：" << GetGluedFragmentZstdCount() << " 条的残片是【若干不相邻的片段拼起来的】"
                        << "（压缩时那些'去别处抄 N 字节'的指令指向字典，抄不到），所以不能当一整句读，"
                        << "中间可能有缺失。发送者昵称/头像会尽量按群成员表补回来。"
                        << "这是硬边界：被抄走的那部分字节在本条数据里根本不存在（只有'去哪抄'的指令），"
                        << "所以不管怎么改算法都补不回来 —— 唯一的办法是提供 MsgDict 字典。";
            }
        }

        if (noFragmentCount > 0)
        {
            // 一条都取不出来的情况，还要再分一层：决定"还有没有别的路可走"的是霍夫曼码表放在哪。
            warning << "剩下 " << noFragmentCount << " 条一个字节都取不出来，原因是字面量被霍夫曼编码了。";
            const size_t inBlock = GetHuffmanInBlockZstdMsgCount();
            const size_t inDict = GetHuffmanInDictZstdMsgCount();
            if (inBlock > 0)
            {
                warning << "其中 " << inBlock << " 条的码表就写在数据块里 —— 这条路上还有救，"
                        << "只要在程序里自己实现一遍霍夫曼解码就能把内容读出来（同一条消息也可能两种都有）。";
            }
            if (inDict > 0)
            {
                warning << "另有 " << inDict << " 条的码表存在微信字典里，没有字典就彻底没办法。";
            }
        }

        warning << "把解密后的 MsgDict 放到 res/zstd/ 目录下（或用环境变量 WECHAT_ZSTD_DICT 指向该文件），再导出一次就能完整解开。";
        m_logger->write(warning.str());
    }

    std::ostringstream stream;
    
    int minutes = seconds / 60;
    int hours = minutes / 60;
    stream << std::setfill('0') << std::setw(2) << hours << ':'
        << std::setfill('0') << std::setw(2) << (minutes % 60) << ':'
        << std::setfill('0') << std::setw(2) << (seconds % 60);
    
    m_logger->write(formatString(m_resManager.getLocaleString((m_cancelled ? "Cancelled in %s." : "Completed in %s.")), stream.str().c_str()));
    
    notifyComplete(m_cancelled);
    
    return true;
}

bool Exporter::exportUser(Friend& user, std::string& userOutputPath)
{
    std::string uidMd5 = user.getHash();
    
    std::string userBase = combinePath("Documents", uidMd5);
    // Use display name first, it it can't be created, use uid hash
    userOutputPath = user.getOutputFileName();
    std::string outputBase = combinePath(m_output, userOutputPath);
    if (!existsDirectory(outputBase))
    {
        if (!makeDirectory(outputBase))
        {
            userOutputPath = user.getHash();
            outputBase = combinePath(m_output, userOutputPath);
            if (!existsDirectory(outputBase))
            {
                if (!makeDirectory(outputBase))
                {
                    return false;
                }
            }
        }
    }
    
    if (!m_options.isTextMode())
    {
        std::string portraitPath = combinePath(outputBase, "Portrait");
        makeDirectory(portraitPath);
        std::string defaultPortrait = combinePath(portraitPath, "DefaultAvatar.png");
        copyFile(combinePath(m_workDir, "res", "DefaultAvatar.png"), defaultPortrait, true);
    }
    /*
    if (false && (m_options & SPO_IGNORE_EMOJI) == 0)
    {
        std::string emojiPath = combinePath(outputBase, "Emoji");
        makeDirectory(emojiPath);
    }
     */
    
    // if (m_options.isIncrementalExporting())
    {
        std::string path = combinePath(m_output, WXEXP_DATA_FOLDER, user.getUsrName());
        makeDirectory(path);
        
        m_exportContext->prepareUserDatabase(user, m_output);
    }
    
    m_logger->write(formatString(m_resManager.getLocaleString("Handling account: %s, WeChat Id: %s"), user.getDisplayName().c_str(), user.getUsrName().c_str()));
    
    m_logger->write(m_resManager.getLocaleString("Reading account info."));
    m_logger->write(m_resManager.getLocaleString("Reading chat info"));
    
    Friends friends;
    std::vector<Session> sessions;
    loadUserFriendsAndSessions(user, friends, sessions);
    
    m_logger->write(formatString(m_resManager.getLocaleString("%d chats found."), (int)(sessions.size())));
    
    Friend* myself = friends.getFriend(user.getHash());
    if (NULL == myself)
    {
        Friend& newUser = friends.addFriend(user.getHash());
        newUser = user;
        myself = &user;
    }
    
    std::string userBody;
    
    std::map<std::string, std::map<std::string, void *>>::const_iterator itUser = m_usersAndSessionsFilter.cend();
    if (!m_usersAndSessionsFilter.empty())
    {
        std::string nameForFilter = m_options.isFilteredByName() ? user.getDisplayName() : user.getUsrName();
        itUser = m_usersAndSessionsFilter.find(nameForFilter);
    }
    
    bool pdfOutput = (m_options.isPdfMode() && NULL != m_pdfConverter);
    if (pdfOutput)
    {
        m_pdfConverter->makeUserDirectory(userOutputPath);
    }
    
#ifdef USING_DOWNLOADER
    Downloader downloader(m_logger);
#else
    TaskManager taskManager(m_logger);
#endif
#ifndef NDEBUG
    m_logger->debug("UA: " + m_wechatInfo.buildUserAgent());
#endif
    
#ifdef USING_DOWNLOADER
    downloader.setUserAgent(m_wechatInfo.buildUserAgent());
#else
    taskManager.setUserAgent(m_wechatInfo.buildUserAgent());
#endif

    MessageParser msgParser(*m_iTunesDb, *m_iTunesDbShare, taskManager, friends, *myself, m_options, m_workDir, outputBase, m_resManager);
    ExportOption textOptions(m_options);
    textOptions.setTextMode();
    MessageParser textMsgParser(*m_iTunesDb, *m_iTunesDbShare, taskManager, friends, *myself, textOptions, m_workDir, outputBase, m_resManager);
    
    if (!m_options.isTextMode())
    {
#ifndef NDEBUG
        m_logger->debug("Download avatar: *" + user.getPortrait() + "* => " + combinePath(outputBase, "Portrait", user.getLocalPortrait()));
#endif
        msgParser.copyPortraitIcon(NULL, user, combinePath(outputBase, "Portrait"));
        // downloader.addTask(user.getPortrait(), combinePath(outputBase, "Portrait", user.getLocalPortrait()), 0);
    }
    
    // Export Contacts
    // std::map<std::string, Friend>
    // WeChat Id/Display Name/Portrait URL
    // csv
    std::string csvContents;
    std::vector<const Friend *>friendList;
    friends.toArraySortedByDisplayName(friendList);
    std::string oneQuato = "\"";
    std::string twoQuatos = "\"\"";
    std::string twoQuatos2 = "\",\"";
    for (auto it = friendList.cbegin(); it != friendList.cend(); ++it)
    {
#ifdef NDEBUG   // Release
        if ((*it)->isSubscription() || (*it)->isChatroom())
        {
            continue;
        }

        std::string wechatId = (*it)->getWxName();
        std::string displayName = (*it)->getDisplayName();
        replaceAll(displayName, oneQuato, twoQuatos);
        csvContents += oneQuato + wechatId + twoQuatos2 + displayName + twoQuatos2 + (*it)->getPortrait() + twoQuatos2 + (*it)->buildTagDesc(m_tags) + "\"\r\n";
#else
        std::string wechatId = (*it)->getWxName();
        if (wechatId == (*it)->getUsrName())
        {
            wechatId.clear();
        }
        std::string displayName = (*it)->getDisplayName();
        replaceAll(displayName, oneQuato, twoQuatos);
        csvContents += oneQuato + (*it)->getUsrName() + twoQuatos2 + wechatId + twoQuatos2 + displayName + twoQuatos2 + (*it)->buildTagDesc(m_tags) + twoQuatos2 + (*it)->getPortrait() + "\"\r\n";
#endif
    }
    std::string contactPath = combinePath(m_output, userOutputPath + "_Contacts.csv");
    writeFile(contactPath, csvContents);
    
    std::string weChatIdFormat = m_resManager.getLocaleString(" (WeChat ID: %s)");

    std::set<std::string> sessionFileNames;
    for (std::vector<Session>::iterator it = sessions.begin(); it != sessions.end(); ++it)
    {
        if (m_cancelled)
        {
            break;
        }
        
        if (!m_usersAndSessionsFilter.empty() && itUser != m_usersAndSessionsFilter.cend() && !(itUser->second.empty()))
        {
            std::map<std::string, void *>::const_iterator itSession = itUser->second.cend();
            const std::string& nameForFilter = m_options.isFilteredByName() ? it->getDisplayName() : it->getUsrName();
            if ((itSession = itUser->second.find(nameForFilter)) == itUser->second.cend())
            {
                continue;
            }
            
            it->setData(itSession->second);
        }
        
        int recordCount = it->getRecordCount();
        if (m_options.isIncrementalExporting())
        {
            int64_t maxMsgId = 0;
            m_exportContext->getMaxId(user.getUsrName(), it->getUsrName(), maxMsgId);
            if (maxMsgId > 0)
            {
                recordCount = SessionParser::calcNumberOfMessages(*it, maxMsgId);
            }
        }

		notifySessionStart(it->getUsrName(), it->getData(), recordCount);
        
        if (!buildFileNameForUser(*it, sessionFileNames))
        {
            m_logger->write(formatString(m_resManager.getLocaleString("Can't build directory name for chat: %s. Skip it."), it->getDisplayName().c_str()));
			notifySessionComplete(it->getUsrName(), it->getData(), m_cancelled);
            continue;
        }
        
        std::string sessionDisplayName = it->getDisplayName();
#ifndef NDEBUG
        m_logger->write(formatString(m_resManager.getLocaleString("%d/%d: Handling the chat with %s"), (std::distance(sessions.begin(), it) + 1), sessions.size(), sessionDisplayName.c_str()) + " uid:" + it->getUsrName());
#else
        m_logger->write(formatString(m_resManager.getLocaleString("%d/%d: Handling the chat with %s"), (std::distance(sessions.begin(), it) + 1), sessions.size(), sessionDisplayName.c_str()));
#endif
        if (!isSubscriptionIncluded() && it->isSubscription())
        {
            m_logger->write(formatString(m_resManager.getLocaleString("Skip subscription: %s"), sessionDisplayName.c_str()));
			notifySessionComplete(it->getUsrName(), it->getData(), m_cancelled);
            continue;
        }
        if (!m_options.isTextMode())
        {
            // Download avatar for session
            msgParser.copyPortraitIcon(&(*it), *it, combinePath(outputBase, "Portrait"));
        }
        int count = exportSession(*myself, msgParser, textMsgParser, *it, userBase, outputBase);
        
        m_logger->write(formatString(m_resManager.getLocaleString("Succeeded handling %d messages."), count));

        if (count > 0 && !m_options.isJsonMode())
        {
            std::string userItem = m_resManager.getTemplate("listitem");
            
            std::string userItemText = sessionDisplayName;
            if (!it->isChatroom())
            {
                std::string wxName = it->isWxNameEmpty() ? "" : it->getWxName();
                if (!wxName.empty() && userItemText != wxName)
                {
                    userItemText += formatString(weChatIdFormat, wxName.c_str());
                }
            }
            
            replaceAll(userItem, "%%ITEMPICPATH%%", "Portrait/" + it->getLocalPortrait());
            if (!m_options.isTextMode())
            {
                replaceAll(userItem, "%%ITEMLINK%%", encodeUrl(it->getOutputFileName()) + "/index." + m_extName);
                replaceAll(userItem, "%%ITEMTEXT%%", safeHTML(userItemText));
            }
            else
            {
                replaceAll(userItem, "%%ITEMLINK%%", it->getOutputFileName() + "." + m_extName);
                replaceAll(userItem, "%%ITEMTEXT%%", userItemText);
            }
            
            userBody += userItem;
        }

		notifySessionComplete(it->getUsrName(), it->getData(), m_cancelled);
        
        if (pdfOutput)
        {
            // std::string 
            std::string htmlFileName = combinePath(outputBase, it->getOutputFileName(), "index." + m_extName);
            if (existsFile(htmlFileName))
            {
                std::string pdfFileName = combinePath(m_output, "pdf", userOutputPath, it->getOutputFileName() + ".pdf");
                // taskManager.convertPdf(&(*it), htmlFileName, pdfFileName, m_pdfConverter);
                m_pdfConverter->convert(htmlFileName, pdfFileName);
            }
        }
    }

    if (!m_options.isJsonMode())
    {
    std::string html = m_resManager.getTemplate("listframe");
    replaceAll(html, "%%USERNAME%%", " - " + user.getDisplayName());
    replaceAll(html, "%%TBODY%%", userBody);
    
    std::string fileName = combinePath(outputBase, "index." + m_extName);
    writeFile(fileName, html);
    }

    size_t dlCount = 0;
    size_t prevDlCount = 0;
    if (m_cancelled)
    {
#ifdef USING_DOWNLOADER
        downloader.cancel();
#else
        taskManager.cancel();
#endif
    }
    else
    {
#ifdef USING_DOWNLOADER
        dlCount = downloader.getRunningCount();
        prevDlCount = dlCount;
        if (dlCount > 0)
        {
            m_logger->write("Waiting for tasks: " + std::to_string(dlCount));
        }
#else
        std::string queueDesc;
        dlCount = taskManager.getNumberOfQueue(queueDesc);
        prevDlCount = dlCount;
        if (dlCount > 0)
        {
            m_logger->write("Waiting for tasks: " + queueDesc);
        }
        taskManager.shutdown();
#endif
    }

    notifyTasksStart(user.getUsrName(), static_cast<uint32_t>(dlCount));
    
#ifdef USING_DOWNLOADER
    downloader.shutdown();
#else
    unsigned int timeout = m_cancelled ? 0 : 512;
    for (int idx = 1; ; ++idx)
    {
        if (taskManager.waitForCompltion(timeout))
        {
            break;
        }
        
        if (m_cancelled)
        {
            taskManager.cancel();
            timeout = 0;
        }
        else if ((idx % 2) == 0)
        {
            std::string queueDesc;
            size_t curDlCount = taskManager.getNumberOfQueue(queueDesc);
            if (curDlCount != prevDlCount)
            {
                notifyTasksProgress(user.getUsrName(), static_cast<uint32_t>(prevDlCount - curDlCount), static_cast<uint32_t>(dlCount));
                prevDlCount = curDlCount;
            }
        }
    }
#endif

    if (dlCount != prevDlCount)
    {
        notifyTasksProgress(user.getUsrName(), static_cast<uint32_t>(dlCount - prevDlCount), static_cast<uint32_t>(dlCount));
    }
    notifyTasksComplete(user.getUsrName(), m_cancelled);
    
#ifndef NDEBUG
    // m_logger->debug(formatString("Total Downloads: %d", downloader.getCount()));
    // m_logger->debug("Download Stats: " + downloader.getStats());
#endif

    return true;
}

bool Exporter::loadUserFriendsAndSessions(const Friend& user, Friends& friends, std::vector<Session>& sessions, bool detailedInfo/* = true*/)
{
    std::string uidMd5 = user.getHash();
    std::string userBase = combinePath("Documents", uidMd5);

    std::string wcdbPath = m_iTunesDb->findRealPath(combinePath(userBase, "DB", "WCDB_Contact.sqlite"));
    FriendsParser friendsParser(detailedInfo);
#ifndef NDEBUG
    friendsParser.setOutputPath(m_output);
#endif
    friendsParser.parseWcdb(wcdbPath, friends);

    m_logger->debug("WeChat Friends(" + std::to_string(friends.friends.size()) + ") for: " + user.getDisplayName() + " loaded.");
    
    m_tags.clear();
    if (detailedInfo)
    {
        friendsParser.parseFriendTags(m_iTunesDb, user.getHash(), m_tags);
    }

    SessionsParser sessionsParser(m_iTunesDb, m_iTunesDbShare, friends, m_wechatInfo.getCellDataVersion(), m_logger, detailedInfo);
    
    sessionsParser.parse(user, sessions);
 
    std::sort(sessions.begin(), sessions.end(), SessionLastMsgTimeCompare());
    
#ifndef NDEBUG
    int idx = 0;
    for (auto it = sessions.cbegin(); it != sessions.cend(); ++it)
    {
        if (it->isSubscription())
        {
            continue;
        }
        
        printf("%u : %s\t%s\r\n",it->getLastMessageTime(), it->getDisplayName().c_str(), it->getUsrName().c_str());
        idx ++;
        if (idx > 20)
        {
            // break;
        }
    }
    
    idx = 0;
#endif
    
    // m_logger->debug("WeChat Sessions for: " + user.getDisplayName() + " loaded.");
    return true;
}

bool Exporter::buildScriptFile(const std::string& fileName, std::vector<std::string>::const_iterator b, std::vector<std::string>::const_iterator e, const PageInfo& page) const
{
    std::string scripts = m_resManager.getTemplate("scripts");
    Json::Value jsonMsgs(Json::arrayValue);
    for (auto it = b; it != e; ++it)
    {
        jsonMsgs.append(*it);
    }
    Json::StreamWriterBuilder builder;
#ifndef NDEBUG
    builder["indentation"] = "\t";  // assume default for comments is None
    builder["emitUTF8"] = true;
#else
    builder["indentation"] = "";
#endif
    std::string moreMsgs = Json::writeString(builder, jsonMsgs);

    replaceAll(scripts, "%%JSON_DATA%%", moreMsgs);
    
    // std::string dataFileName = combinePath(dataPath, "msg-" + page.getFileName() + ".js");
    writeFile(fileName, scripts);
    
    return true;
}

int Exporter::exportSession(const Friend& user, const MessageParser& msgParser, const MessageParser& textMsgParser, const Session& session, const std::string& userBase, const std::string& outputBase)
{
    (void)userBase;
    if (session.isDbFileEmpty())
    {
        return 0;
    }
    
    const bool jsonMode = m_options.isJsonMode();
    std::string sessionBasePath = combinePath(outputBase, session.getOutputFileName(), "Files");
    if (!m_options.isTextMode())
    {
        std::string portraitPath = combinePath(sessionBasePath, "Portrait");
        makeDirectory(portraitPath);

        // 顺手把默认头像拷进输出目录：群聊里"发送者认不出来"的消息会用它兜底，
        // 这样 JSON 里的 avatar_src / HTML 里的头像都不会指向一个不存在的文件。
        copyFile(combinePath(m_workDir, "res", "DefaultAvatar.png"),
                 combinePath(portraitPath, "DefaultAvatar.png"), false);

        makeDirectory(combinePath(sessionBasePath, "Emoji"));
    }

    std::vector<std::string> messages;
    std::vector<std::string>::size_type numberOfExportedMsgs = 0;
    if (session.getRecordCount() > 0)
    {
        messages.reserve(session.getRecordCount());
    }
    
    int64_t maxMsgId = 0;
    m_exportContext->getMaxId(user.getUsrName(), session.getUsrName(), maxMsgId);
    if (m_options.isIncrementalExporting())
    {
        m_exportContext->prepareSessionTable(session);
    }

#if !defined(NDEBUG) || defined(DBG_PERF)
    m_logger->debug("DB: " + session.getDbFile() + " Table: Chat_" + session.getHash());
#endif
    
    int numberOfMsgs = 0;
    SessionParser sessionParser(m_options);
    std::unique_ptr<SessionParser::MessageEnumerator> enumerator(sessionParser.buildMsgEnumerator(session, maxMsgId));
    std::vector<TemplateValues> assetTvs;
    std::vector<TemplateValues> textTvs;
    std::unique_ptr<Pager> pager;
    
    std::string dataPath;
    if (!jsonMode)
    {
        dataPath = combinePath(outputBase, session.getOutputFileName(), "Files", "Data");
        makeDirectory(dataPath);
    
    if (m_options.isAsyncLoading())
    {
        if (m_options.isPagerByYear())
        {
            pager.reset((Pager *)(new YearPager()));
        }
        else if (m_options.isPagerByMonth())
        {
            pager.reset((Pager *)(new YearMonthPager()));
        }
        else
        {
            pager.reset((Pager *)(new NumberPager(PAGE_SIZE)));
        }
    }
    else
    {
            pager.reset(new Pager());
        }
    }
    
    Json::StreamWriterBuilder jsonBuilder;
#ifndef NDEBUG
    jsonBuilder["indentation"] = "\t";
    jsonBuilder["emitUTF8"] = true;
#else
    jsonBuilder["indentation"] = "";
#endif
    
    WXMSG msg;
#if !defined(NDEBUG) || defined(DBG_PERF)
    m_logger->debug("Start exporting session");
#endif
    while (enumerator->nextMessage(msg))
    {
#if !defined(NDEBUG) || defined(DBG_PERF)
        // m_logger->debug("Export msg: " + msg.msgId);
#endif
        if (m_options.isIncrementalExporting())
        {
            m_exportContext->insertMessage(session, msg);
        }
        
        if (msg.msgIdValue > maxMsgId)
        {
            maxMsgId = msg.msgIdValue;
        }
        
        const WXMSG rawMsg = msg;
        assetTvs.clear();
        WXMSG assetMsg = msg;
        if (assetMsg.msgSvrId == 3345521924176616553 || assetMsg.msgSvrId == 4603027869624605596 || assetMsg.msgSvrId == 4425678268269394625) {
            printf("调试用");
        }
        if (!msgParser.parse(assetMsg, session, assetTvs))
        {
            if (hasDebugLogs() && msgParser.hasError())
            {
                m_logger->debug(msgParser.getError());
            }
        }

        if (jsonMode)
        {
            textTvs.clear();
            WXMSG textMsg = rawMsg;
            if (!textMsgParser.parse(textMsg, session, textTvs))
            {
                if (hasDebugLogs() && textMsgParser.hasError())
                {
                    m_logger->debug(textMsgParser.getError());
                }
            }
            
            messages.push_back(Json::writeString(jsonBuilder, buildJsonMessage(user, session, rawMsg, assetTvs, textTvs)));
        }
        else
        {
            exportMessage(session, assetTvs, messages);
            pager->buildNewPage(&assetMsg, messages);
        }
        ++numberOfMsgs;

        
        notifySessionProgress(session.getUsrName(), session.getData(), numberOfMsgs, session.getRecordCount());
#if !defined(NDEBUG) || defined(DBG_PERF)
        // m_logger->debug("Finish exporting msg: " + msg.msgId);
#endif
        if (m_cancelled)
        {
            break;
        }
    }

#if !defined(NDEBUG) || defined(DBG_PERF)
    m_logger->debug("Finish exporting session");
#endif

    if (maxMsgId > 0)
    {
        m_exportContext->setMaxId(user.getUsrName(), session.getUsrName(), maxMsgId);
    }
    
    if (numberOfMsgs == 0)  // no messages or no new messages for incremental exporting
    {
        return (maxMsgId > 0) ? 1 : numberOfMsgs;
    }
    
    std::string contentOfMembers;
    if (session.isChatroom())
    {
        // Export memebers
    }
    
    std::string rawMsgFileName = combinePath(m_output, WXEXP_DATA_FOLDER, session.getOwner()->getUsrName(), session.getUsrName() + ".dat");
    if (m_options.isIncrementalExporting())
    {
        m_logger->debug("Merge incremental messages.");
        mergeMessages(rawMsgFileName, messages);
    }
    
    m_logger->debug("Save messages for incremental exporting.");
    serializeMessages(rawMsgFileName, messages);
    
    // m_logger->debug("After serializeMessages.");
    if (jsonMode)
    {
        std::string fileName = combinePath(outputBase, session.getOutputFileName(), "index." + m_extName);
        std::string json = "[" + join(messages.cbegin(), messages.cend(), ",") + "]";
        if (!writeFile(fileName, json))
        {
            m_logger->write("Failed to write chat history file: " + fileName);
        }
        return numberOfMsgs;
    }

    if (numberOfMsgs > 0)
    {
        Json::Value jsonPages(Json::arrayValue);
        
        if (pager->hasPages())
        {
            numberOfExportedMsgs = 0;
            auto pages = pager->getPages();
            for (auto it = pages.cbegin(); it != pages.cend(); ++it)
            {
                auto b = messages.cbegin() + numberOfExportedMsgs;
                auto e = b + it->getCount();
                buildScriptFile(combinePath(dataPath, "msg-" + it->getFileName() + ".js"), b, e, *it);
                numberOfExportedMsgs += it->getCount();
                
                Json::Value jsonPage(Json::objectValue);
                jsonPage["numnberOfMsgs"] = it->getCount();
                jsonPage["text"] = it->getText();
                jsonPage["page"] = it->getPage() + 1;
                if (it->getYear() > 0)
                {
                    jsonPage["year"] = it->getYear();
                }
                if (it->getMonth() > 0)
                {
                    jsonPage["month"] = it->getMonth();
                }
                jsonPages.append(jsonPage);
            }
        }
        
        Json::StreamWriterBuilder builder;
#ifndef NDEBUG
        builder["indentation"] = "\t";  // assume default for comments is None
        builder["emitUTF8"] = true;
#else
        builder["indentation"] = "";
#endif
        std::string pageData = Json::writeString(builder, jsonPages);

        auto b = messages.cbegin();
        // No page for text mode
        auto e = (m_options.isTextMode() || m_options.isSyncLoading() || (messages.size() <= PAGE_SIZE)) ? messages.cend() : (b + PAGE_SIZE);
        
        // const size_t numberOfMessages = std::distance(e, messages.cend());
        const size_t numberOfMessages = numberOfMsgs;
        const size_t numberOfPages = (messages.size() + PAGE_SIZE - 1) / PAGE_SIZE;
        
#if USING_NEW_TEMPLATE
        std::map<std::string, std::string> values;
        
#ifndef NDEBUG
        values["%%USRNAME%%"] = user.getUsrName() + " - " + user.getHash();
        values["%%SESSION_USRNAME%%"] = session.getUsrName() + " - " + session.getHash();
#else
        values["%%USRNAME%%"] = "";
        values["%%SESSION_USRNAME%%"] = "";
#endif
        values["%%DISPLAYNAME%%"] = session.getDisplayName();
        values["%%WX_CHAT_HISTORY%%"] = m_resManager.getLocaleString("WeChat Chat History");
        values["%%ASYNC_LOADING_TYPE%%"] = m_options.getLoadingDataOnScroll() ? "onscroll" : "initial";
        
        if (m_options.isAsyncLoading())
        {
            if (m_options.hasPager())
            {
                values["%%ASYNC_LOADING_TYPE%%"] = "pager";
                if (m_options.isPagerByYear())
                {
                    values["%%PAGER_TYPE%%"] = "2";
                }
                else if (m_options.isPagerByMonth())
                {
                    values["%%PAGER_TYPE%%"] = "3";
                }
                else
                {
                    values["%%PAGER_TYPE%%"] = "1";
                }
            }
            else
            {
                values["%%ASYNC_LOADING_TYPE%%"] = "onscroll";
            }
        }
        else
        {
            values["%%ASYNC_LOADING_TYPE%%"] = "";
        }

        values["%%SIZE_OF_PAGE%%"] = std::to_string(PAGE_SIZE);
        values["%%NUMBER_OF_MSGS%%"] = std::to_string(numberOfMessages);
        values["%%NUMBER_OF_PAGES%%"] = std::to_string(numberOfPages);

        values["%%DATA_PATH%%"] = "Files/Data";
        values["%%PAGE_DATA%%"] = pageData;
        
        // m_logger->debug("Before join");
        if (!m_options.isHtmlMode() || m_options.isSyncLoading())
        {
            values["%%BODY%%"] = join(messages.cbegin(), messages.cend(), "");
        }
        // m_logger->debug("After join");
        values["%%HEADER_FILTER%%"] = m_options.isSupportingFilter() ? m_resManager.getTemplate("filter") : "";

        const std::string& html = m_resManager.buildFromTemplate("frame", values);
        m_logger->debug("After build html from template");
        
#else   // NOT USING_NEW_TEMPLATE
        
        std::string html = m_resManager.getTemplate("frame");
#if !defined(NDEBUG) || defined(DBG_PERF)
        if (html.empty())
        {
            m_logger->write("Template file is empty: frame");
        }
#endif
        
#ifndef NDEBUG
        replaceAll(html, "%%USRNAME%%", user.getUsrName() + " - " + user.getHash());
        replaceAll(html, "%%SESSION_USRNAME%%", session.getUsrName() + " - " + session.getHash());
#else
        replaceAll(html, "%%USRNAME%%", "");
        replaceAll(html, "%%SESSION_USRNAME%%", "");
#endif
        replaceAll(html, "%%DISPLAYNAME%%", session.getDisplayName());
        replaceAll(html, "%%WX_CHAT_HISTORY%%", m_resManager.getLocaleString("WeChat Chat History"));
        replaceAll(html, "%%ASYNC_LOADING_TYPE%%", m_options.getLoadingDataOnScroll() ? "onscroll" : "initial");
        
        replaceAll(html, "%%SIZE_OF_PAGE%%", std::to_string(PAGE_SIZE));
        replaceAll(html, "%%NUMBER_OF_MSGS%%", std::to_string(numberOfMessages));
        replaceAll(html, "%%NUMBER_OF_PAGES%%", std::to_string(numberOfPages));
        
        replaceAll(html, "%%DATA_PATH%%", "Files/Data");
        
        replaceAll(html, "%%PAGE_DATA%%", pageData);
        
        replaceAll(html, "%%BODY%%", join(b, e, ""));
        replaceAll(html, "%%HEADER_FILTER%%", m_options.isSupportingFilter() ? m_resManager.getTemplate("filter") : "");
        
#endif
        
        std::string fileName = combinePath(outputBase, session.getOutputFileName(), "index." + m_extName);
        if (!writeFile(fileName, html))
        {
            m_logger->write("Failed to write chat history file: " + fileName);
        }
        // m_logger->debug("Finish writing html file");
    }
    
    // m_logger->debug("Session exporting ends.");
    
    return numberOfMsgs;
}

bool Exporter::exportMessage(const Session& session, const std::vector<TemplateValues>& tvs, std::vector<std::string>& messages)
{
    std::string content;
    for (std::vector<TemplateValues>::const_iterator it = tvs.cbegin(); it != tvs.cend(); ++it)
    {
#if USING_NEW_TEMPLATE
        content.append(m_resManager.buildFromTemplate(it->getName(), it->getValues()));
#else
        content.append(buildContentFromTemplateValues(*it));
#endif
    }
    
    messages.push_back(content);
    return m_cancelled;
}

bool Exporter::exportPageToFile(const Friend& user, const Session& session, const std::vector<TemplateValues>& tvs, std::vector<std::string>& messages, const PageInfo& pageInfo, const std::string& outputBase)
{
    if (messages.empty())
    {
        return true;
    }
    
    std::string dataPath = combinePath(outputBase, session.getOutputFileName(), "Files", "Data");
    makeDirectory(dataPath);
    
    std::string rawMsgFileName = combinePath(m_output, WXEXP_DATA_FOLDER, session.getOwner()->getUsrName(), session.getUsrName() + ".dat");
    if (m_options.isIncrementalExporting())
    {
        m_logger->debug("Merge incremental messages.");
        mergeMessages(rawMsgFileName, messages);
    }
    
    m_logger->debug("Save messages for incremental exporting.");
    serializeMessages(rawMsgFileName, messages);
    
    // m_logger->debug("After serializeMessages.");

    // auto b = messages.cbegin();
    // No page for text mode
    // auto e = (((m_options & (SPO_TEXT_MODE | SPO_SYNC_LOADING)) != 0) || (messages.size() <= PAGE_SIZE)) ? messages.cend() : (b + PAGE_SIZE);
    
    // const size_t numberOfMessages = std::distance(e, messages.cend());
    // const size_t numberOfPages = (numberOfMessages + PAGE_SIZE - 1) / PAGE_SIZE;
    
#if USING_NEW_TEMPLATE
    std::map<std::string, std::string> values;
    
#ifndef NDEBUG
    values["%%USRNAME%%"] = user.getUsrName() + " - " + user.getHash();
    values["%%SESSION_USRNAME%%"] = session.getUsrName() + " - " + session.getHash();
#else
    values["%%USRNAME%%"] = "";
    values["%%SESSION_USRNAME%%"] = "";
#endif
    values["%%DISPLAYNAME%%"] = session.getDisplayName();
    values["%%WX_CHAT_HISTORY%%"] = m_resManager.getLocaleString("WeChat Chat History");
    values["%%ASYNC_LOADING_TYPE%%"] = m_options.getLoadingDataOnScroll() ? "onscroll" : "initial";
    
    values["%%SIZE_OF_PAGE%%"] = std::to_string(PAGE_SIZE);
    // values["%%NUMBER_OF_MSGS%%"] = std::to_string(numberOfMessages);
    // values["%%NUMBER_OF_PAGES%%"] = std::to_string(numberOfPages);

    values["%%DATA_PATH%%"] = "Files/Data";

    // m_logger->debug("Before join");
    values["%%BODY%%"] = join(messages.cbegin(), messages.cend(), "");
    // m_logger->debug("After join");
    values["%%HEADER_FILTER%%"] = m_options.isSupportingFilter() ? m_resManager.getTemplate("filter") : "";

    const std::string& html = m_resManager.buildFromTemplate("frame", values);
    m_logger->debug("After build html from template");
#else   // NOT USING_NEW_TEMPLATE
    std::string html = m_resManager.getTemplate("frame");
#if !defined(NDEBUG) || defined(DBG_PERF)
    if (html.empty())
    {
        m_logger->write("Template file is empty: frame");
    }
#endif
#ifndef NDEBUG
    replaceAll(html, "%%USRNAME%%", user.getUsrName() + " - " + user.getHash());
    replaceAll(html, "%%SESSION_USRNAME%%", session.getUsrName() + " - " + session.getHash());
#else
    replaceAll(html, "%%USRNAME%%", "");
    replaceAll(html, "%%SESSION_USRNAME%%", "");
#endif
    replaceAll(html, "%%DISPLAYNAME%%", session.getDisplayName());
    replaceAll(html, "%%WX_CHAT_HISTORY%%", m_resManager.getLocaleString("WeChat Chat History"));
    replaceAll(html, "%%ASYNC_LOADING_TYPE%%", m_options.getLoadingDataOnScroll() ? "onscroll" : "initial");
    
    replaceAll(html, "%%SIZE_OF_PAGE%%", std::to_string(PAGE_SIZE));
    // replaceAll(html, "%%NUMBER_OF_MSGS%%", std::to_string(numberOfMessages));
    // replaceAll(html, "%%NUMBER_OF_PAGES%%", std::to_string(numberOfPages));
    
    replaceAll(html, "%%DATA_PATH%%", "Files/Data");
    
    replaceAll(html, "%%BODY%%", join(messages.cbegin(), messages.cend(), ""));
    replaceAll(html, "%%HEADER_FILTER%%", m_options.isSupportingFilter() ? m_resManager.getTemplate("filter") : "");
    
#endif

    std::string outputFileName = "index";
    if (pageInfo.getPage() > 0)
    {
        outputFileName += "-" + std::to_string(pageInfo.getPage());
    }
    outputFileName += m_extName;
    
    std::string fullFileName = combinePath(outputBase, session. getOutputFileName(), outputFileName);
    if (!writeFile(fullFileName, html))
    {
        m_logger->write("Failed to write chat history file: " + fullFileName);
    }
    // m_logger->debug("Finish writing html file");
    
    // if ((m_options & SPO_SYNC_LOADING) == 0 && numberOfPages > 0)
    {
        // makeDirectory(dataPath);

        // for (size_t page = 0; page < numberOfPages; ++page)
        {
            // b = e;
            std::string scripts = m_resManager.getTemplate("scripts");
            // e = (page == (numberOfPages - 1)) ? messages.cend() : (b + PAGE_SIZE);
            Json::Value jsonMsgs(Json::arrayValue);
            for (auto it = messages.cbegin(); it != messages.cend(); ++it)
            {
                jsonMsgs.append(*it);
            }
            Json::StreamWriterBuilder builder;
#ifndef NDEBUG
            builder["indentation"] = "\t";  // assume default for comments is None
            builder["emitUTF8"] = true;
#else
            builder["indentation"] = "";
#endif
            std::string moreMsgs = Json::writeString(builder, jsonMsgs);

            replaceAll(scripts, "%%JSON_DATA%%", moreMsgs);
            
            fullFileName = combinePath(dataPath, "msg-" + std::to_string(pageInfo.getPage() + 1) + ".js");
            writeFile(fullFileName, scripts);
        }
    }
    
    return true;
}

void Exporter::serializeMessages(const std::string& fileName, const std::vector<std::string>& messages)
{
    File file;
    size_t byteWriten = 0;
    if (file.open(fileName, false))
    {
        uint32_t size = htonl(static_cast<uint32_t>(messages.size()));
        file.write(reinterpret_cast<const unsigned char *>(&size), sizeof(size), byteWriten);
        for (std::vector<std::string>::const_iterator it = messages.cbegin(); it != messages.cend(); ++it)
        {
            size = htonl(static_cast<uint32_t>(it->size()));
            file.write(reinterpret_cast<const unsigned char *>(&size), sizeof(size), byteWriten);
            // appendFile(fileName, reinterpret_cast<const unsigned char *>(&size), sizeof(size));
            file.write(reinterpret_cast<const unsigned char *>(it->c_str()), it->size(), byteWriten);
        }
        file.close();
    }
}

void Exporter::unserializeMessages(const std::string& fileName, std::vector<std::string>& messages)
{
    std::vector<unsigned char> data;
    if (!readFile(fileName, data))
    {
        messages.clear();
        return;
    }
    
    size_t dataSize = data.size();
    if (dataSize < sizeof(uint32_t))
    {
        return;
    }
    
    size_t offset = 0;
    uint32_t itemSize = 0;
    memcpy(&itemSize, &data[offset], sizeof(uint32_t));
    offset += sizeof(uint32_t);
    itemSize = ntohl(itemSize);
    
    messages.clear();
    messages.reserve(itemSize);
    
    uint32_t sizeOfString = 0;
    for (uint32_t idx = 0; idx < itemSize; ++idx)
    {
        if (offset + sizeof(uint32_t) > dataSize)
        {
            break;
        }
        memcpy(&sizeOfString, &data[offset], sizeof(uint32_t));
        offset += sizeof(uint32_t);
        sizeOfString = ntohl(sizeOfString);
        
        if (offset + sizeOfString > dataSize)
        {
            break;
        }
        
        messages.emplace_back(reinterpret_cast<const char *>(&data[offset]), sizeOfString);
        offset += sizeOfString;
    }
}

void Exporter::mergeMessages(const std::string& fileName, std::vector<std::string>& messages)
{
    std::vector<std::string> orgMessages;
    unserializeMessages(fileName, orgMessages);
    
    // std::string contents = readFile(fileName);
    if (!m_options.isDesc())
    {
        // ASC
        messages.swap(orgMessages);
    }
    
    messages.reserve(messages.size() + orgMessages.size());
    messages.insert(messages.cend(), orgMessages.cbegin(), orgMessages.cend());
}

bool Exporter::buildFileNameForUser(Friend& user, std::set<std::string>& existingFileNames)
{
    std::string names[] = {user.getDisplayName(), user.getUsrName(), user.getHash()};
    
    bool succeeded = false;
    for (int idx = 0; idx < 3; ++idx)
    {
        std::string outputFileName = removeInvalidCharsForFileName(names[idx]);
        if (isValidFileName(outputFileName))
        {
            if ( existingFileNames.find(outputFileName) != existingFileNames.cend())
            {
                int idx = 1;
                while (idx++)
                {
                    if (existingFileNames.find(outputFileName + "_" + std::to_string(idx)) == existingFileNames.cend())
                    {
                        outputFileName += "_" + std::to_string(idx);
                        break;
                    }
                }
            }
            user.setOutputFileName(outputFileName);
            existingFileNames.insert(outputFileName);
            succeeded = true;
            break;
        }
    }
    
    return succeeded;
}

void Exporter::releaseITunes()
{
    if (NULL != m_iTunesDb)
    {
        delete m_iTunesDb;
        m_iTunesDb = NULL;
    }
    if (NULL != m_iTunesDbShare)
    {
        delete m_iTunesDbShare;
        m_iTunesDbShare = NULL;
    }
}

bool Exporter::loadITunes(bool detailedInfo/* = true*/)
{
    releaseITunes();
    
#ifndef USING_DECODED_ITUNESBACKUP
    m_iTunesDb = new ITunesDb(m_backup, "Manifest.db");
#else
    m_iTunesDb = new DecodedWechatITunesDb(m_backup, "Manifest.db");
#endif
    if (!detailedInfo)
    {
        std::function<bool(const char*, int)> fn = std::bind(&Exporter::filterITunesFile, this, std::placeholders::_1, std::placeholders::_2);
        m_iTunesDb->setLoadingFilter(fn);
    }
    if (!m_iTunesDb->load("AppDomain-com.tencent.xin", !detailedInfo))
    {
        return false;
    }
#ifndef USING_DECODED_ITUNESBACKUP
    m_iTunesDbShare = new ITunesDb(m_backup, "Manifest.db");
#else
    m_iTunesDbShare = new DecodedWechatITunesDb(m_backup, "Manifest.db");
#endif
    
    if (!m_iTunesDbShare->load("AppDomainGroup-group.com.tencent.xin"))
    {
        // Optional
        // return false;
    }
    
    return true;
}

std::string Exporter::getITunesVersion() const
{
    return NULL != m_iTunesDb ? m_iTunesDb->getVersion() : "";
}

std::string Exporter::getIOSVersion() const
{
    return NULL != m_iTunesDb ? m_iTunesDb->getIOSVersion() : "";
}

std::string Exporter::getWechatVersion() const
{
    return m_wechatInfo.getVersion();
}

std::string Exporter::buildContentFromTemplateValues(const TemplateValues& tv) const
{
#if !defined(NDEBUG) && defined(SAMPLING_TMPL)
    std::string alignment = "";
#endif
    std::string content = m_resManager.getTemplate(tv.getName());
    for (TemplateValues::const_iterator it = tv.cbegin(); it != tv.cend(); ++it)
    {
        if (startsWith(it->first, "%"))
        {
            replaceAll(content, it->first, it->second);
        }
#if !defined(NDEBUG) && defined(SAMPLING_TMPL)
        if (it->first == "%%ALIGNMENT%%")
        {
            alignment = it->second;
        }
#endif
    }
    
    std::string::size_type pos = 0;

    while ((pos = content.find("%%", pos)) != std::string::npos)
    {
        std::string::size_type posEnd = content.find("%%", pos + 2);
        if (posEnd == std::string::npos)
        {
            break;
        }
        
        content.erase(pos, posEnd + 2 - pos);
    }
    
#if !defined(NDEBUG) && defined(SAMPLING_TMPL)
    std::string fileName = "sample_" + tv.getName() + alignment + ".html";
    writeFile(combinePath(m_output, "dbg", fileName), content);
#endif
    
    return content;
}

void Exporter::notifyStart()
{
    if (m_notifier)
    {
        m_notifier->onStart();
    }
}

void Exporter::notifyComplete(bool cancelled/* = false*/)
{
    if (m_notifier)
    {
        m_notifier->onComplete(cancelled);
    }
}

void Exporter::notifyProgress(uint32_t numberOfMessages, uint32_t numberOfTotalMessages)
{
    if (m_notifier)
    {
        m_notifier->onProgress(numberOfMessages, numberOfTotalMessages);
    }
}

void Exporter::notifySessionStart(const std::string& sessionUsrName, void * sessionData, uint32_t numberOfTotalMessages)
{
    if (m_notifier)
    {
        m_notifier->onSessionStart(sessionUsrName, sessionData, numberOfTotalMessages);
    }
}

void Exporter::notifySessionComplete(const std::string& sessionUsrName, void * sessionData, bool cancelled/* = false*/)
{
    if (m_notifier)
    {
        m_notifier->onSessionComplete(sessionUsrName, sessionData, cancelled);
    }
}

void Exporter::notifySessionProgress(const std::string& sessionUsrName, void * sessionData, uint32_t numberOfMessages, uint32_t numberOfTotalMessages)
{
    if (m_notifier)
    {
        m_notifier->onSessionProgress(sessionUsrName, sessionData, numberOfMessages, numberOfTotalMessages);
    }
}

void Exporter::notifyTasksStart(const std::string& usrName, uint32_t numberOfTotalTasks)
{
    if (m_notifier)
    {
        m_notifier->onTasksStart(usrName, numberOfTotalTasks);
    }
}

void Exporter::notifyTasksComplete(const std::string& usrName, bool cancelled/* = false*/)
{
    if (m_notifier)
    {
        m_notifier->onTasksComplete(usrName, cancelled);
    }
}

void Exporter::notifyTasksProgress(const std::string& usrName, uint32_t numberOfCompletedTasks, uint32_t numberOfTotalTasks)
{
    if (m_notifier)
    {
        m_notifier->onTasksProgress(usrName, numberOfCompletedTasks, numberOfTotalTasks);
    }
}

bool Exporter::filterITunesFile(const char *file, int flags) const
{
    if (startsWith(file, "Documents/MMappedKV/"))
    {
        return startsWith(file, "mmsetting", 20);
    }
    
    if (std::strncmp(file, "Documents/MapDocument/", 22) == 0 ||
        std::strncmp(file, "Library/WebKit/", 15) == 0)
    {
        return false;
    }
    
    const char *str = std::strchr(file, '/');
    if (str != NULL)
    {
        str = std::strchr(str + 1, '/');
        if (str != NULL)
        {
            if (std::strncmp(str, "/Audio/", 7) == 0 ||
                std::strncmp(str, "/Img/", 5) == 0 ||
                std::strncmp(str, "/OpenData/", 10) == 0 ||
                std::strncmp(str, "/Video/", 7) == 0 ||
                std::strncmp(str, "/appicon/", 9) == 0 ||
                std::strncmp(str, "/translate/", 11) == 0 ||
                std::strncmp(str, "/Brand/", 7) == 0 ||
                std::strncmp(str, "/Pattern_v3/", 12) == 0 ||
                std::strncmp(str, "/WCPay/", 7) == 0)
            {
                return false;
            }
        }
    }
    
    return true;
}
