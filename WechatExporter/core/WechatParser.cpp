//
//  WechatParser.cpp
//  WechatExporter
//
//  Created by Matthew on 2020/9/30.
//  Copyright © 2020 Matthew. All rights reserved.
//

#include "WechatParser.h"
// 缺字典时的兜底文案（标记 + 占位）统一定义在这里，MessageParser 那边解析时要用同一份约定
#include "WechatCompressedText.h"
#include <cstdio>
#include <iostream>
#include <fstream>
#include <cmath>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <codecvt>
#include <locale>
#include <sqlite3.h>
#include <libxml/parser.h>
#include <libxml/tree.h>
#include <libxml/xpath.h>
#include <json/json.h>
#include <plist/plist.h>
// 我们需要用 zstd 的"高级 API"来加载不带字典头的裸字典（ZSTD_createDDict_advanced），
// 它声明在 ZSTD_STATIC_LINKING_ONLY 保护区里，所以必须在 include 之前先定义这个宏。
#define ZSTD_STATIC_LINKING_ONLY
#include <zstd.h>
#include <cstdlib>
#include <mutex>
#include <atomic>

#include "WechatObjects.h"
#include "RawMessage.h"
#include "XmlParser.h"
#include "ZstdLiteralRecovery.h"
#include "MMKVReader.h"
#include "FileSystem.h"

#ifdef _WIN32
#include <atlconv.h>
#endif

static bool isValidUtf8(const char* data, size_t size)
{
    size_t i = 0;
    while (i < size)
    {
        unsigned char c = static_cast<unsigned char>(data[i]);
        if (c <= 0x7F)
        {
            ++i;
            continue;
        }

        size_t extra = 0;
        if ((c & 0xE0) == 0xC0)
        {
            if (c < 0xC2)
            {
                return false;
            }
            extra = 1;
        }
        else if ((c & 0xF0) == 0xE0)
        {
            extra = 2;
        }
        else if ((c & 0xF8) == 0xF0)
        {
            if (c > 0xF4)
            {
                return false;
            }
            extra = 3;
        }
        else
        {
            return false;
        }

        if (i + extra >= size)
        {
            return false;
        }

        for (size_t j = 1; j <= extra; ++j)
        {
            unsigned char cc = static_cast<unsigned char>(data[i + j]);
            if ((cc & 0xC0) != 0x80)
            {
                return false;
            }
        }

        if (extra == 2)
        {
            unsigned char c1 = static_cast<unsigned char>(data[i + 1]);
            if (c == 0xE0 && c1 < 0xA0)
            {
                return false;
            }
            if (c == 0xED && c1 >= 0xA0)
            {
                return false;
            }
        }
        else if (extra == 3)
        {
            unsigned char c1 = static_cast<unsigned char>(data[i + 1]);
            if (c == 0xF0 && c1 < 0x90)
            {
                return false;
            }
            if (c == 0xF4 && c1 > 0x8F)
            {
                return false;
            }
        }

        i += extra + 1;
    }

    return true;
}

static bool decodeUtf16(const char* data, size_t size, bool littleEndian, std::string& out)
{
    if ((size % 2) != 0)
    {
        return false;
    }

    std::u16string utf16;
    utf16.reserve(size / 2);
    for (size_t i = 0; i < size; i += 2)
    {
        uint16_t codeUnit = littleEndian
            ? (static_cast<unsigned char>(data[i]) | (static_cast<unsigned char>(data[i + 1]) << 8))
            : ((static_cast<unsigned char>(data[i]) << 8) | static_cast<unsigned char>(data[i + 1]));
        utf16.push_back(static_cast<char16_t>(codeUnit));
    }

    try
    {
        std::wstring_convert<std::codecvt_utf8_utf16<char16_t>, char16_t> conv;
        out = conv.to_bytes(utf16);
        return true;
    }
    catch (...)
    {
        return false;
    }
}

static std::string decodeBytes(const char* data, size_t size)
{
    if (NULL == data || size == 0)
    {
        return "";
    }

    if (isValidUtf8(data, size))
    {
        return std::string(data, size);
    }

    std::string decoded;
    if (decodeUtf16(data, size, true, decoded))
    {
        return decoded;
    }
    if (decodeUtf16(data, size, false, decoded))
    {
        return decoded;
    }

    std::string fallback;
    fallback.reserve(size);
    for (size_t i = 0; i < size; ++i)
    {
        unsigned char c = static_cast<unsigned char>(data[i]);
        fallback.push_back((c < 0x80) ? static_cast<char>(c) : '?');
    }
    return fallback;
}

// 微信（WCDB）会把一部分消息体用 zstd + 训练字典压缩后写进 Chat_xxx 表，
// 压缩帧头里记着所用到字典的编号（DictID）。没有同编号的字典，这类帧就永远解不开，
// 所以这里维护一张"已加载字典"表：key 是 DictID，value 是 zstd 的字典对象（DDict）。
namespace
{
    // 微信消息字典的编号。实测 iOS 微信 8.0.x 的消息压缩帧头里写的都是 5，
    // 所以"裸字典"（文件里没写编号的那种）默认也按 5 登记。
    const unsigned WECHAT_MSG_DICT_ID = 5;

    std::mutex g_zstdDictsMutex;
    std::map<unsigned, ZSTD_DDict*> g_zstdDicts;

    // "缺字典"统计，导出结束时会用它给用户一句明确的提示
    std::atomic<unsigned> g_lastMissingDictId(0);    // 最近一次"帧里要求、本地却没有"的编号
    std::atomic<size_t> g_missingDictMsgCount(0);    // 因为缺字典而没解开的消息条数
    std::atomic<size_t> g_fragmentRecoveredMsgCount(0);  // 其中"至少抠出了明文片段"的条数
    std::atomic<size_t> g_unknownDictIdMsgCount(0);      // 其中"帧里压根没写字典编号"的条数

    // 下面这几项是"抠不出片段"时的细分类。分开统计的原因很实际：出路完全不同 ——
    // 码表在块里的，只要愿意实现霍夫曼解码就能读出来；码表在字典里的，没有字典就是没戏。
    std::atomic<size_t> g_huffmanInBlockMsgCount(0);     // 字面量是霍夫曼、码表就在块里（理论上可解）
    std::atomic<size_t> g_huffmanInDictMsgCount(0);      // 字面量是霍夫曼、码表在字典里（必须有字典）
    std::atomic<size_t> g_gluedFragmentMsgCount(0);      // 片段里夹着"复制指令"，也就是粘接处可能有断裂
    std::atomic<size_t> g_recoveredBytes(0);             // 累计还原出的字节数
    std::atomic<size_t> g_originalBytes(0);              // 这些消息在帧头里声明的原文总字节数
}

bool LoadWechatZstdDict(const std::string& filePath, unsigned assumedDictId)
{
    std::ifstream input(filePath, std::ios::binary);
    if (!input)
    {
        return false;
    }

    std::vector<unsigned char> data((std::istreambuf_iterator<char>(input)),
                                    std::istreambuf_iterator<char>());
    if (data.size() < 8)
    {
        return false;
    }

    // 第一步：按"标准 zstd 字典"加载（文件自带字典头），这样能直接读到文件里写的 DictID
    ZSTD_DDict* ddict = ZSTD_createDDict(data.data(), data.size());
    unsigned dictId = (NULL != ddict) ? ZSTD_getDictID_fromDDict(ddict) : 0;

    if (NULL != ddict && 0 == dictId)
    {
        // 能当字典用，但文件里没有字典头（俗称"裸字典"），读不到编号，换成下面第二种方式
        ZSTD_freeDDict(ddict);
        ddict = NULL;
    }

    if (NULL == ddict)
    {
        // 第二步：按"裸字典"加载，编号只能由我们指定（默认 5 = 微信消息字典）
        dictId = (assumedDictId != 0) ? assumedDictId : WECHAT_MSG_DICT_ID;
        ddict = ZSTD_createDDict_advanced(data.data(), data.size(),
                                          ZSTD_dlm_byCopy, ZSTD_dct_rawContent, ZSTD_defaultCMem);
        if (NULL == ddict)
        {
            return false;
        }
    }

    // 走到这里说明是按"裸字典"收下的：任何 >=8 字节的文件都能这么加载成功，
    // 包括目录里混进来的 README.md 这种文本文件（实测踩过：它被当成 5 号裸字典，
    // 顶掉了真字典，导致全部压缩消息报 Dictionary mismatch）。
    // 所以裸字典不允许顶替已经登记的标准字典（带字典头、DictID 非 0 的那种）。
    bool rawFallback = (0 == ZSTD_getDictID_fromDDict(ddict));

    std::lock_guard<std::mutex> guard(g_zstdDictsMutex);
    std::map<unsigned, ZSTD_DDict*>::iterator it = g_zstdDicts.find(dictId);
    if (it != g_zstdDicts.end())
    {
        if (rawFallback && 0 != ZSTD_getDictID_fromDDict(it->second))
        {
            ZSTD_freeDDict(ddict);
            return false;
        }
        ZSTD_freeDDict(it->second);
        it->second = ddict;
    }
    else
    {
        g_zstdDicts[dictId] = ddict;
    }
    return true;
}

size_t LoadWechatZstdDictsFromDirectory(const std::string& dirPath)
{
    std::vector<std::string> subDirectories;
    std::vector<std::string> subFiles;
    if (!listDirectory(dirPath, subDirectories, subFiles))
    {
        return 0;
    }

    size_t loaded = 0;
    for (const std::string& file : subFiles)
    {
        if (LoadWechatZstdDict(combinePath(dirPath, file)))
        {
            ++loaded;
        }
    }
    return loaded;
}

std::vector<unsigned> GetLoadedWechatZstdDictIds()
{
    std::lock_guard<std::mutex> guard(g_zstdDictsMutex);

    std::vector<unsigned> ids;
    for (std::map<unsigned, ZSTD_DDict*>::const_iterator it = g_zstdDicts.begin(); it != g_zstdDicts.end(); ++it)
    {
        ids.push_back(it->first);
    }
    return ids;
}

bool HasWechatZstdDict(unsigned dictId)
{
    std::lock_guard<std::mutex> guard(g_zstdDictsMutex);
    return g_zstdDicts.find(dictId) != g_zstdDicts.end();
}

unsigned GetLastMissingZstdDictId()
{
    return g_lastMissingDictId.load();
}

size_t GetMissingZstdDictCount()
{
    return g_missingDictMsgCount.load();
}

size_t GetFragmentRecoveredZstdCount()
{
    return g_fragmentRecoveredMsgCount.load();
}

size_t GetUnknownDictIdZstdMsgCount()
{
    return g_unknownDictIdMsgCount.load();
}

size_t GetHuffmanInBlockZstdMsgCount()
{
    return g_huffmanInBlockMsgCount.load();
}

size_t GetHuffmanInDictZstdMsgCount()
{
    return g_huffmanInDictMsgCount.load();
}

size_t GetGluedFragmentZstdCount()
{
    return g_gluedFragmentMsgCount.load();
}

size_t GetRecoveredZstdBytes()
{
    return g_recoveredBytes.load();
}

size_t GetOriginalZstdBytes()
{
    return g_originalBytes.load();
}

void ResetMissingZstdDictStats()
{
    g_lastMissingDictId = 0;
    g_missingDictMsgCount = 0;
    g_fragmentRecoveredMsgCount = 0;
    g_unknownDictIdMsgCount = 0;
    g_huffmanInBlockMsgCount = 0;
    g_huffmanInDictMsgCount = 0;
    g_gluedFragmentMsgCount = 0;
    g_recoveredBytes = 0;
    g_originalBytes = 0;
}

// 粗判一段内容像不像"正常的微信消息"。用途：帧要求的字典没登记时，我们会拿别的字典去碰运气
// （zstd 用 DDict 解压时不校验编号），碰运气有可能解出一堆二进制乱码，这里把它筛掉，
// 免得把乱码当成消息内容写进导出结果。
static bool looksLikeDecodedMessage(const std::string& text)
{
    if (text.size() < 4)
    {
        return false;
    }

    const size_t sampleSize = (text.size() < 512) ? text.size() : 512;
    size_t controlChars = 0;
    for (size_t i = 0; i < sampleSize; ++i)
    {
        unsigned char c = static_cast<unsigned char>(text[i]);
        // 可打印字符、换行、制表符都算正常；UTF-8 的中文等都在 0x80 以上，也放行
        if (c >= 0x20 || c == '\n' || c == '\r' || c == '\t')
        {
            continue;
        }
        ++controlChars;
    }

    return controlChars * 10 <= sampleSize;   // 控制字符超过 10% 就当乱码
}

// 用某一份具体的字典把 zstd 数据解开，返回解压后的原始字节（失败返回空串）
static std::string decompressZstdUsingDDict(const void* content, size_t size, ZSTD_DDict* ddict)
{
    ZSTD_DCtx* dctx = ZSTD_createDCtx();
    if (NULL == dctx)
    {
        return "";
    }

    std::string output;
    unsigned long long decompSize = ZSTD_getFrameContentSize(content, size);
    if (decompSize != ZSTD_CONTENTSIZE_ERROR &&
        decompSize != ZSTD_CONTENTSIZE_UNKNOWN &&
        decompSize > 0)
    {
        std::vector<char> buf(static_cast<size_t>(decompSize));
        size_t result = ZSTD_decompress_usingDDict(dctx,
                                                   buf.data(), buf.size(),
                                                   static_cast<const char*>(content), size,
                                                   ddict);
        if (!ZSTD_isError(result))
        {
            output.assign(buf.data(), result);
        }
    }

    if (output.empty())
    {
        // 帧里没写解压后的大小（或者上面那条路没走通），改用流式解压兜底
        if (!ZSTD_isError(ZSTD_DCtx_refDDict(dctx, ddict)))
        {
            ZSTD_inBuffer input = { content, size, 0 };
            std::vector<char> chunk(ZSTD_DStreamOutSize());
            while (input.pos < input.size)
            {
                ZSTD_outBuffer out = { chunk.data(), chunk.size(), 0 };
                size_t ret = ZSTD_decompressStream(dctx, &out, &input);
                if (ZSTD_isError(ret))
                {
                    output.clear();
                    break;
                }
                output.append(chunk.data(), out.pos);
                if (ret == 0)
                {
                    break;
                }
            }
        }
    }

    ZSTD_freeDCtx(dctx);
    return output;
}

// 试着用"已经登记过的字典"解开这段数据，成功时返回解压并转码后的文本，失败返回空串。
// frameDictId：帧头里写的字典编号（0 表示这份数据压根没用字典）。
// exactMatch：true = 用的就是帧里要求的那个编号的字典；false = 是拿别的字典碰运气解开的。
static std::string decompressZstdWithDicts(const void* content, size_t size, unsigned& frameDictId, bool& exactMatch)
{
    frameDictId = ZSTD_getDictID_fromFrame(content, size);
    exactMatch = false;

    // 帧头里没写字典编号，**不代表这份数据没用字典**。
    // 微信（WCDB）有一批消息的压缩帧就是不带 DictID 的（压缩时把"写编号"这个开关关了），
    // 但正文照样要靠字典里的霍夫曼码表才解得开。所以编号为 0 时不能直接放弃，
    // 应该拿已经登记过的字典挨个试一遍 —— 行为跟 libzstd 给 DDict 解压时"只看内容不看编号"是一致的。

    // 候选字典：先放帧里点名的那个，再放其它已经登记的（碰运气）
    std::vector<std::pair<ZSTD_DDict*, bool> > candidates;
    {
        std::lock_guard<std::mutex> guard(g_zstdDictsMutex);
        std::map<unsigned, ZSTD_DDict*>::const_iterator exact = g_zstdDicts.find(frameDictId);
        if (exact != g_zstdDicts.end())
        {
            candidates.push_back(std::make_pair(exact->second, true));
        }
        for (std::map<unsigned, ZSTD_DDict*>::const_iterator it = g_zstdDicts.begin(); it != g_zstdDicts.end(); ++it)
        {
            if (it->first != frameDictId)
            {
                candidates.push_back(std::make_pair(it->second, false));
            }
        }
    }

    for (size_t i = 0; i < candidates.size(); ++i)
    {
        std::string raw = decompressZstdUsingDDict(content, size, candidates[i].first);
        if (raw.empty())
        {
            continue;
        }

        std::string decoded = decodeBytes(raw.data(), raw.size());
        if (!candidates[i].second && !looksLikeDecodedMessage(decoded))
        {
            continue;    // 碰运气解出来的东西不像消息，丢掉
        }

        exactMatch = candidates[i].second;
        return decoded;
    }

    return "";
}


// 拿不到字典时的兜底：把帧里"不依赖字典"的字面量抠出来当线索用。
//
// ⚠️ 有个很容易误会的地方：抠出来的字面量**不是连续的一整段原文**，而是被"复制指令"切开的
// 好几段按顺序粘在一起（实测有片段的压缩消息条条如此）。所以**不能**把它当完整正文读 ——
// 比如一条 URL 可能被粘成 "pydxapp.spdb.com.cAppApp.apk" 这种看着像乱码的样子。
//
// 唯一的例外：字面量总长恰好等于帧头声明的原文长度，说明这条消息的输出全在字面量里、
// 压根没用上字典 —— 那就是**原文**，可以不加任何标记直接返回。
static std::string recoverFragmentsWithoutDict(const void* content, size_t size)
{
    std::string fragments;
    bool hasUnrecoverableLiterals = false;
    ZstdLiteralRecoveryInfo info;
    if (!extractZstdLiteralFragments(content, size, fragments, hasUnrecoverableLiterals, &info) ||
        !looksLikePlainFragment(fragments))
    {
        // 一个字面量都拿不到。这时"码表在块里"还是"码表在字典里"决定了还有没有下一步可走，
        // 所以分开统计：前者只要实现一遍霍夫曼解码就能读出来，后者必须有字典。
        if (info.huffmanInBlockCount > 0)
        {
            ++g_huffmanInBlockMsgCount;
        }
        if (info.huffmanInDictCount > 0)
        {
            ++g_huffmanInDictMsgCount;
        }
        return WECHAT_COMPRESSED_UNAVAILABLE_TEXT;
    }

    ++g_fragmentRecoveredMsgCount;
    const std::string clean = sanitizeUtf8(fragments);

    const unsigned long long declared = ZSTD_getFrameContentSize(content, size);
    const bool hasDeclared = (declared != ZSTD_CONTENTSIZE_ERROR &&
                              declared != ZSTD_CONTENTSIZE_UNKNOWN && declared > 0);
    if (hasDeclared)
    {
        g_originalBytes += static_cast<size_t>(declared);
        g_recoveredBytes += static_cast<size_t>(declared < fragments.size() ? declared : fragments.size());
    }

    if (info.sequenceCount > 0)
    {
        // 有"复制指令"就说明字面量被切过，粘接处可能有断裂 —— 这个信息要能传到提示里去。
        ++g_gluedFragmentMsgCount;
    }

    if (hasDeclared && !hasUnrecoverableLiterals && fragments.size() == static_cast<size_t>(declared))
    {
        return clean;   // 全在字面量里，等于完整还原，不该挂"内容不完整"的标记
    }

    return std::string(WECHAT_COMPRESSED_FRAGMENT_MARKER) + clean;
}

static std::string decodeMessageContent(const void* content, size_t size, int compressionType)
{
    if (NULL == content || size == 0)
    {
        return "";
    }

    const char* raw = reinterpret_cast<const char*>(content);
    const uint8_t* bytes = reinterpret_cast<const uint8_t*>(content);
    const bool isZstd = (size >= 4 &&
                         bytes[0] == 0x28 && bytes[1] == 0xB5 &&
                         bytes[2] == 0x2F && bytes[3] == 0xFD);

    if (compressionType == 4 || isZstd)
    {
        unsigned frameDictId = 0;
        bool exactMatch = false;
        std::string withDict = decompressZstdWithDicts(content, size, frameDictId, exactMatch);
        if (!withDict.empty())
        {
            return withDict;
        }

        // 帧头里写着"用了第 N 号字典"，但本地没有这份字典：
        // 这种情况下无字典解压是必然失败的，没必要再往下试，直接给出明确的原因，
        // 同时把编号记下来，导出结束时会汇总提示用户去补字典。
        if (frameDictId != 0 && !HasWechatZstdDict(frameDictId))
        {
            g_lastMissingDictId = frameDictId;
            ++g_missingDictMsgCount;

            // 字典指望不上时，退一步把「字面量」里的明文片段抠出来。
            // 细节（以及"片段不能当整句读"这个坑）见 recoverFragmentsWithoutDict。
            return recoverFragmentsWithoutDict(content, size);
        }

        unsigned long long decompSize = ZSTD_getFrameContentSize(content, size);
        if (decompSize != ZSTD_CONTENTSIZE_ERROR &&
            decompSize != ZSTD_CONTENTSIZE_UNKNOWN &&
            decompSize > 0)
        {
            std::vector<char> buf(static_cast<size_t>(decompSize));
            size_t result = ZSTD_decompress(buf.data(), static_cast<size_t>(decompSize), content, size);
            if (!ZSTD_isError(result))
            {
                return decodeBytes(buf.data(), result);
            }
        }

        ZSTD_DStream* stream = ZSTD_createDStream();
        if (NULL != stream)
        {
            size_t initResult = ZSTD_initDStream(stream);
            if (!ZSTD_isError(initResult))
            {
                ZSTD_inBuffer input = { content, size, 0 };
                std::vector<char> outBuf(ZSTD_DStreamOutSize());
                std::string decompressed;

                while (input.pos < input.size)
                {
                    ZSTD_outBuffer output = { outBuf.data(), outBuf.size(), 0 };
                    size_t ret = ZSTD_decompressStream(stream, &output, &input);
                    if (ZSTD_isError(ret))
                    {
                        decompressed.clear();
                        break;
                    }
                    decompressed.append(outBuf.data(), output.pos);
                    if (ret == 0)
                    {
                        break;
                    }
                }

                ZSTD_freeDStream(stream);

                if (!decompressed.empty())
                {
                    return decodeBytes(decompressed.data(), decompressed.size());
                }
            }
            else
            {
                ZSTD_freeDStream(stream);
            }
        }

        // 走到这里说明：帧里没点名要字典（或者字典其实有、但解压仍然失败）。
        // 同样先试试能不能抠出明文片段，抠不出来再给纯占位文案。
        // 帧里没写字典编号的失败也要记进"缺字典"统计 —— 它多半还是缺字典
        // （微信有一批帧就是不写编号），只是我们说不出是第几号。
        if (0 == frameDictId)
        {
            ++g_missingDictMsgCount;
            ++g_unknownDictIdMsgCount;
        }

        return recoverFragmentsWithoutDict(content, size);
    }

    return decodeBytes(raw, size);
}

template<class T>
bool parseMembers(const std::string& xml, T& f)
{
    bool result = false;
    xmlDocPtr doc = NULL;
    xmlXPathContextPtr xpathCtx = NULL;
    xmlXPathObjectPtr xpathObj = NULL;
    xmlNodeSetPtr xpathNodes = NULL;

    doc = xmlParseMemory(xml.c_str(), static_cast<int>(xml.size()));
    if (doc == NULL) { goto end; }

    xpathCtx = xmlXPathNewContext(doc);
    if(xpathCtx == NULL) { goto end; }
    
    xpathObj = xmlXPathEvalExpression(BAD_CAST("//RoomData/Member"), xpathCtx);
    if(xpathObj == NULL) { goto end; }
    
    xpathNodes = xpathObj->nodesetval; //从xpath object中得到node set
    if ((xpathNodes) && (xpathNodes->nodeNr > 0))
    {
        for (int i = 0; i < xpathNodes->nodeNr; i++)
        {
            xmlNode *cur = xpathNodes->nodeTab[i];
            xmlChar* uidPtr = xmlGetProp(cur, reinterpret_cast<const xmlChar *>("UserName"));
            if (NULL == uidPtr)
            {
                continue;
            }
            
            std::string uid = reinterpret_cast<char *>(uidPtr);
            xmlFree(uidPtr);
            
            std::string displayName;
            
            cur = cur->xmlChildrenNode;
            while (cur != NULL)
            {
                if ((!xmlStrcmp(cur->name, reinterpret_cast<const xmlChar *>("DisplayName"))))
                {
                    xmlChar *dnPtr = xmlNodeGetContent(cur);
                    if (NULL != dnPtr)
                    {
                        displayName = reinterpret_cast<char *>(dnPtr);
                        xmlFree(dnPtr);
                    }
                    break;
                }
                cur = cur->next;
            }

            f.addMember(uid, displayName);
        }
    }
    
    result = true;
    
    end:
    if (xpathObj) { xmlXPathFreeObject(xpathObj); }
    if (xpathCtx) { xmlXPathFreeContext(xpathCtx); }
    if (doc) { xmlFreeDoc(doc); }
    
    return result;
}

LoginInfo2Parser::LoginInfo2Parser(ITunesDb *iTunesDb, Logger* logger) : m_iTunesDb(iTunesDb), m_logger(logger)
{
}

void LoginInfo2Parser::debugLog(const std::string& log)
{
    if (NULL != m_logger)
    {
        m_logger->debug(log);
    }
}

std::string LoginInfo2Parser::getError() const
{
    return m_error;
}

bool LoginInfo2Parser::parse(std::vector<Friend>& users)
{
    std::string loginInfo2 = "Documents/LoginInfo2.dat";
    std::string realPath = m_iTunesDb->findRealPath(loginInfo2);
    
    if (!realPath.empty())
    {
        parse(realPath, users);
    }
    else
    {
        debugLog("Documents/LoginInfo2.dat not exists.");
        // return false;
    }
    
    parseUserFromFolder(users);
    
    if (users.empty())
    {
        return false;
    }

    MMSettingInMMappedKVFilter filter;
    ITunesFileVector mmsettings = m_iTunesDb->filter(filter);
    
    std::map<std::string, std::string> mmsettingFiles;  // hash => usrName
    for (ITunesFilesConstIterator it = mmsettings.cbegin(); it != mmsettings.cend(); ++it)
    {
        debugLog("mmsetting: " + (*it)->relativePath  + " => " + (*it)->fileId);
        std::string fileName = filter.parse((*it));
        fileName = fileName.substr(filter.getPrefix().size());
        if (fileName.empty())
        {
            continue;
        }
        
        std::string usrNameHash = md5(fileName);
        mmsettingFiles[usrNameHash] = fileName;
    }
    
    for (std::vector<Friend>::iterator it = users.begin(); it != users.end(); ++it)
    {
        debugLog("Parse user:" + it->getUsrName() + "(" + it->getHash() + ") => " + it->getDisplayName());
        MMSettingParser mmsettingParser(m_iTunesDb);
        if (mmsettingParser.parse(it->getHash()))
        {
            debugLog("Succeeded to parse mmsetting:" + it->getUsrName());
            
            it->setUsrName(mmsettingParser.getUsrName());
            it->setWxName(mmsettingParser.getWxName());
            if (it->isDisplayNameEmpty())
            {
                it->setDisplayName(mmsettingParser.getDisplayName());
            }
            it->setPortrait(mmsettingParser.getPortrait());
            it->setPortraitHD(mmsettingParser.getPortraitHD());
        }
        else
        {
            debugLog("Failed to parse mmsetting:" + it->getUsrName());

            // Check mmsettings.archive in MMappedKV folde
            if (it->getUsrName().empty())
            {
                std::map<std::string, std::string>::const_iterator it2 = mmsettingFiles.find(it->getHash());
                if (it2 != mmsettingFiles.cend())
                {
                    it->setUsrName(it2->second);
                }
            }
            if (!(it->getUsrName().empty()))
            {
                std::string realPath = m_iTunesDb->findRealPath("Documents/MMappedKV/mmsetting.archive." + it->getUsrName());
                std::string realCrcPath = m_iTunesDb->findRealPath("Documents/MMappedKV/mmsetting.archive." + it->getUsrName() + ".crc");
                if (!realPath.empty() && !realCrcPath.empty())
                {
                    MMKVParser parser(m_logger);

                    debugLog("Parse MMKV file: Documents/MMappedKV/mmsetting.archive." + it->getUsrName() + " => " + realPath);
                    debugLog("Parse MMKV file: Documents/MMappedKV/mmsetting.archive." + it->getUsrName() + ".crc => " + realCrcPath);

                    if (parser.parse(realPath, realCrcPath))
                    {
                        debugLog("Succeeded to parse mmkv:" + it->getUsrName());
                        
                        if (it->isDisplayNameEmpty())
                        {
                            it->setDisplayName(parser.getDisplayName());
                        }
                        it->setPortrait(parser.getPortrait());
                        it->setPortraitHD(parser.getPortraitHD());
                    }
                    else
                    {
                        debugLog("Failed to parse MMKV: Documents/MMappedKV/mmsetting.archive." + it->getUsrName());
                    }
                }
                else
                {
                    debugLog("MMKV file not exists: Documents/MMappedKV/mmsetting.archive." + it->getUsrName());
                }
            }
        }
    }
    
    auto it = users.begin();
    while (it != users.end())
    {
        if (it->getUsrName().empty())
        {
            debugLog("Erase: md5=" + it->getHash() + "* dn=" + it->getDisplayName() + "*");
            m_error += "Erase: md5=" + it->getHash() + "* dn=" + it->getDisplayName() + "* ";
            // erase() invalidates the iterator, use returned iterator
            it = users.erase(it);

        }
        else
        {
            ++it;
        }
    }
    
    return true;
}

bool LoginInfo2Parser::parse(const std::string& loginInfo2Path, std::vector<Friend>& users)
{
    RawMessage msg;
    if (!msg.mergeFile(loginInfo2Path))
    {
        debugLog("Failed to parse Documents/LoginInfo2.dat(pb).");
        return false;
    }
    
    std::string value1;
    if (!msg.parse("1", value1))
    {
        debugLog("Failed to parse field 1 in Documents/LoginInfo2.dat.");
        return false;
    }
    
    users.clear();
    int offset = 0;
    std::string::size_type length = value1.size();
    debugLog("Length of field 1 in Documents/LoginInfo2.dat = " + std::to_string(length));
    while (offset < length)
    {
        debugLog("Offset of field 1 in Documents/LoginInfo2.dat = " + std::to_string(offset) + "/" + std::to_string(length));

        int res = parseUser(value1.c_str() + offset, static_cast<int>(length - offset), users);
        if (res < 0)
        {
            break;
        }
        
        offset += res;
    }
    
    if (NULL != m_logger)
    {
        for (std::vector<Friend>::iterator it = users.begin(); it != users.end(); ++it)
        {
            debugLog("User from Documents/LoginInfo2.dat:" + it->getUsrName() + "(" + it->getHash() + ") => " + it->getDisplayName());
        }
    }
    
    return true;
}

int LoginInfo2Parser::parseUser(const char* data, int length, std::vector<Friend>& users)
{
    uint32_t userBufferLen = 0;
    
    const char* p = calcVarint32Ptr(data, data + length, &userBufferLen);
    if (NULL == p || 0 == userBufferLen)
    {
        return -1;
    }
    
#ifndef NDEBUG
    writeFile("/Users/matthew/Documents/WxExp/LoginInfo2.user.data", (const unsigned char* )p, userBufferLen);
#endif
    RawMessage msg;
    if (!msg.merge(p, userBufferLen))
    {
        return -1;
    }
    
    Friend user;
    
    std::string value;
    if (msg.parse("1", value))
    {
        debugLog("UsrName from Documents/LoginInfo2.dat = " + value);
        user.setUsrName(value);
    }
    if (msg.parse("2", value))
    {
        user.setWxName(value);
    }
    if (msg.parse("3", value))
    {
        debugLog("DisplayName from Documents/LoginInfo2.dat = " + value);
        user.setDisplayName(value);
    }
#ifndef NDEBUG
    if (msg.parse("10.1.2", value))
    {
    }
    if (msg.parse("10.2.2.2", value))
    {
    }
#endif
    users.push_back(user);

    m_error += "LoginInfo2.dat: *" + user.getDisplayName() + "* ";
    
    return static_cast<int>(userBufferLen + (p - data));
}

bool LoginInfo2Parser::parseUserFromFolder(std::vector<Friend>& users)
{
    debugLog("parseUserFromFolder starts...");

    UserFolderFilter filter;
    ITunesFileVector folders = m_iTunesDb->filter(filter);
    
    for (ITunesFilesConstIterator it = folders.cbegin(); it != folders.cend(); ++it)
    {
        std::string fileName = filter.parse((*it));
        m_error += "User Folder: *" + fileName + "*  ";
        if (fileName == "00000000000000000000000000000000")
        {
            continue;
        }

        debugLog("Find User Folder:" + fileName);
        
        bool existing = false;
        std::vector<Friend>::const_iterator it2 = users.cbegin();
        for (; it2 != users.cend(); ++it2)
        {
            if (it2->getHash() == fileName)
            {
                existing = true;
                break;
            }
        }
        
        if (!existing)
        {
            debugLog("New User Folder:" + fileName);
            users.emplace(users.end(), "", fileName);
            m_error += "New User From Folder: *" + fileName + "*  ";
        }
    }

    return true;
}

void MMSettings::clear()
{
    m_usrName.clear();
    m_displayName.clear();
    m_portrait.clear();
    m_portraitHD.clear();
}

std::string MMSettings::getUsrName() const
{
    return m_usrName;
}

std::string MMSettings::getWxName() const
{
    return m_wxName;
}

std::string MMSettings::getDisplayName() const
{
    return m_displayName;
}

std::string MMSettings::getPortrait() const
{
    return m_portrait;
}

std::string MMSettings::getPortraitHD() const
{
    return m_portraitHD;
}

MMKVParser::MMKVParser(Logger *logger) : m_logger(logger)
{
}

void MMKVParser::debugLog(const std::string& log)
{
    if (NULL != m_logger)
    {
        m_logger->debug(log);
    }
}

bool MMKVParser::parse(const std::string& path, const std::string& crcPath)
{
    std::vector<unsigned char> contents;
    uint32_t lastActualSize = 0;
    // 86: usrName
    // 87: wxName
    // 88: DisplayName
    if (readFile(crcPath, contents))
    {
        if (contents.size() >= 36)
        {
            memcpy(&lastActualSize, &contents[32], 4);
            debugLog("MMKV lastActualSize from crc: " + std::to_string(lastActualSize) + " crc file size:" + std::to_string(contents.size()));
        }
        else
        {
            debugLog("MMKV crc file size:" + std::to_string(contents.size()));
        }
        contents.clear();
    }
    else
    {
        debugLog("Failed to read MMKV crc file:" + crcPath);
    }
    
    if (!readFile(path, contents))
    {
        debugLog("Failed to read MMKV file:" + path);
        return false;
    }
    
    debugLog("MMKV file size:" + std::to_string(contents.size()));
    
    uint32_t actualSize = 0;
    if (contents.size() >= 4)
    {
        memcpy(&actualSize, &contents[0], 4);
    }
    if (actualSize <= 0)
    {
        actualSize = lastActualSize;
    }
    
    if (actualSize <= 0)
    {
        debugLog("MMKV actualSize is less than 0: " + std::to_string(actualSize));
        return false;
    }

    actualSize += 4;
    if (contents.size() < actualSize)
    {
        debugLog("MMKV contents size < actualSize: " + std::to_string(contents.size()) + "/" + std::to_string(actualSize));
    }
    
    MMKVReader reader(&contents[0], actualSize);
    reader.seek(8);
    
    while (!reader.isAtEnd())
    {
        // debugLog("MMKV offset: " + std::to_string(reader.getPos()) + "/" + std::to_string(actualSize));

        const auto k = reader.readKey();
        if (k.empty())
        {
            debugLog("MMKV exception: empty key");
            break;
        }
        
        if (k == "86")
        {
            m_usrName = reader.readStringValue();
            // debugLog("MMKV usrName: " + m_usrName);
        }
        else if (k == "87")
        {
            m_wxName = reader.readStringValue();
        }
        else if (k == "88")
        {
            m_displayName = reader.readStringValue();
            // debugLog("MMKV displayName: " + m_displayName);
        }
        else if (k == "headimgurl")
        {
            m_portrait = reader.readStringValue();
        }
        else if (k == "headhdimgurl")
        {
            m_portraitHD = reader.readStringValue();
        }
        else
        {
            reader.skipValue();
        }
    }
    
    return true;
}

MMSettingParser::MMSettingParser(ITunesDb *iTunesDb) : m_iTunesDb(iTunesDb)
{
}

bool MMSettingParser::parse(const std::string& usrNameHash)
{
    clear();
    
    std::string vpath = "Documents/" + usrNameHash + "/mmsetting.archive";
    std::string mmsettingPath = m_iTunesDb->findRealPath(vpath);
    if (mmsettingPath.empty())
    {
        return false;
    }
    
    std::vector<unsigned char> data;
    if (!readFile(mmsettingPath, data))
    {
        return false;
    }
    
    plist_t node = NULL;
    plist_from_memory(reinterpret_cast<const char *>(&data[0]), static_cast<uint32_t>(data.size()), &node, NULL);
    if (NULL == node)
    {
        return false;
    }
    
    std::unique_ptr<void, decltype(&plist_free)> nodePtr(node, &plist_free);
    plist_t objectsNode = plist_access_path(node, 1, "$objects");
    if (NULL == objectsNode || !PLIST_IS_ARRAY(objectsNode))
    {
        return false;
    }

    plist_t keyedUidNodes = plist_array_get_item(objectsNode, 1);
    
    const char* keys[] = {"UsrName", "NickName", "AliasName"};
    for (int idx = 0; idx < sizeof(keys) / sizeof(const char *); ++idx)
    {
        plist_t keyedUidNode = plist_dict_get_item(keyedUidNodes, keys[idx]);
        if (keyedUidNode != NULL && PLIST_IS_UID(keyedUidNode))
        {
            uint64_t uid = 0;
            plist_get_uid_val(keyedUidNode, &uid);
            plist_t keyedItemNode = plist_array_get_item(objectsNode, static_cast<uint32_t>(uid));
            
            uint64_t valueLength = 0;
            const char* pValue = plist_get_string_ptr(keyedItemNode, &valueLength);
            if (pValue == NULL || valueLength == 0)
            {
                continue;
            }
            
            if (idx == 0)
            {
                m_usrName.assign(pValue, valueLength);
            }
            else if (idx == 1)
            {
                m_displayName.assign(pValue, valueLength);
            }
            else if (idx == 2)
            {
                m_wxName.assign(pValue, valueLength);
            }
        }
    }
    
    // "new_dicsetting"
    plist_t keyedUidNode = plist_dict_get_item(keyedUidNodes, "new_dicsetting");
    if (keyedUidNode != NULL && PLIST_IS_UID(keyedUidNode))
    {
        uint64_t uid = 0;
        plist_get_uid_val(keyedUidNode, &uid);
        
        plist_t settingNode = plist_array_get_item(objectsNode, static_cast<uint32_t>(uid));
        if (keyedUidNode != NULL && PLIST_IS_DICT(settingNode))
        {
            plist_t settingKeysNode = plist_dict_get_item(settingNode, "NS.keys");
            plist_t settingValuesNode = plist_dict_get_item(settingNode, "NS.objects");
            
            if (settingKeysNode != NULL && PLIST_IS_ARRAY(settingKeysNode) && settingValuesNode != NULL && PLIST_IS_ARRAY(settingValuesNode))
            {
                uint32_t settingKeysNodeSize = plist_array_get_size(settingKeysNode);
                uint32_t settingValuesNodeSize = plist_array_get_size(settingValuesNode);
                uint32_t minSize = std::min(settingKeysNodeSize, settingValuesNodeSize);
                for (uint32_t idx = 0; idx < minSize; ++idx)
                {
                    plist_t keyedUidNode = plist_array_get_item(settingKeysNode, idx);
                    if (keyedUidNode == NULL || !PLIST_IS_UID(keyedUidNode))
                    {
                        continue;
                    }
                    
                    uint64_t uid = 0;
                    plist_get_uid_val(keyedUidNode, &uid);
                    plist_t keyedItemNode = plist_array_get_item(objectsNode, static_cast<uint32_t>(uid));
                    if (keyedItemNode == NULL || !PLIST_IS_STRING(keyedItemNode))
                    {
                        continue;
                    }
                    
                    uint64_t valueLength = 0;
                    const char* pValue = plist_get_string_ptr(keyedItemNode, &valueLength);
                    
                    if (pValue == NULL || valueLength == 0)
                    {
                        continue;
                    }
                    
                    std::string settingKey(pValue, valueLength);
                    
                    if (settingKey != "headimgurl" && settingKey != "headhdimgurl")
                    {
                        continue;
                    }
                    
                    keyedUidNode = plist_array_get_item(settingValuesNode, idx);
                    if (keyedUidNode == NULL || !PLIST_IS_UID(keyedUidNode))
                    {
                        continue;
                    }
                    
                    uid = 0;
                    plist_get_uid_val(keyedUidNode, &uid);
                    keyedItemNode = plist_array_get_item(objectsNode, static_cast<uint32_t>(uid));
                    if (keyedItemNode == NULL || !PLIST_IS_STRING(keyedItemNode))
                    {
                        continue;
                    }
                    
                    valueLength = 0;
                    pValue = plist_get_string_ptr(keyedItemNode, &valueLength);
                    if (pValue == NULL || valueLength == 0)
                    {
                        continue;
                    }
                    
                    if (settingKey == "headimgurl")
                    {
                        m_portrait.assign(pValue, valueLength);
                    }
                    else if (settingKey == "headhdimgurl")
                    {
                        m_portraitHD.assign(pValue, valueLength);
                    }
                    
                    if (!m_portrait.empty() && !m_portraitHD.empty())
                    {
                        break;
                    }
                }
            }
        }
    }

    return true;
}

FriendsParser::FriendsParser(bool detailedInfo/* = true*/) : m_detailedInfo(detailedInfo)
{
}

#ifndef NDEBUG
void FriendsParser::setOutputPath(const std::string& outputPath)
{
    m_outputPath = outputPath;
}
#endif

bool FriendsParser::parseWcdb(const std::string& mmPath, Friends& friends)
{
    sqlite3 *db = NULL;
    int rc = openSqlite3Database(mmPath, &db);
    if (rc != SQLITE_OK)
    {
        sqlite3_close(db);
        return false;
    }
    
    std::string sql = "SELECT userName,dbContactRemark,dbContactChatRoom,dbContactHeadImage,type FROM Friend";
    sqlite3_stmt* stmt = NULL;
    rc = sqlite3_prepare_v2(db, sql.c_str(), (int)(sql.size()), &stmt, NULL);
    if (rc != SQLITE_OK)
    {
        std::string error = sqlite3_errmsg(db);
        sqlite3_close(db);
        return false;
    }

    while (sqlite3_step(stmt) == SQLITE_ROW)
    {
        int userType = sqlite3_column_int(stmt, 4);
        const char* val = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
        if (NULL == val)
        {
            continue;
        }
        std::string uid = val;
        /*
        if (Friend::isSubscription(uid))
        {
            continue;
        }
         */
        
        Friend& f = friends.addFriend(uid);
        f.setUserType(userType);
        
        parseRemark(sqlite3_column_blob(stmt, 1), sqlite3_column_bytes(stmt, 1), f);
        parseChatroom(sqlite3_column_blob(stmt, 2), sqlite3_column_bytes(stmt, 2), f);
        if (m_detailedInfo)
        {
            parseAvatar(sqlite3_column_blob(stmt, 3), sqlite3_column_bytes(stmt, 3), f);
        }
    }
    
    sqlite3_finalize(stmt);
    
    sql = "SELECT userName,dbContactRemark,dbContactChatRoom,dbContactHeadImage,type FROM OpenIMContact";
    stmt = NULL;
    rc = sqlite3_prepare_v2(db, sql.c_str(), (int)(sql.size()), &stmt, NULL);
    if (rc != SQLITE_OK)
    {
        std::string error = sqlite3_errmsg(db);
        sqlite3_close(db);
        return false;
    }

    while (sqlite3_step(stmt) == SQLITE_ROW)
    {
        int userType = sqlite3_column_int(stmt, 4);
        const char* val = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
        if (NULL == val)
        {
            continue;
        }
        std::string uid = val;
        /*
        if (Friend::isSubscription(uid))
        {
            continue;
        }
         */
        
        Friend& f = friends.addFriend(uid);
        f.setUserType(userType);
        
        parseRemark(sqlite3_column_blob(stmt, 1), sqlite3_column_bytes(stmt, 1), f);
        parseChatroom(sqlite3_column_blob(stmt, 2), sqlite3_column_bytes(stmt, 2), f);
        if (m_detailedInfo)
        {
            parseAvatar(sqlite3_column_blob(stmt, 3), sqlite3_column_bytes(stmt, 3), f);
        }
    }
    
    sqlite3_finalize(stmt);
    
    sqlite3_close(db);
    
#ifndef NDEBUG
    
    if (!m_outputPath.empty())
    {
        std::string data = "usrName\tWxId\tAlias\r\n";
        for (std::map<std::string, Friend>::const_iterator it = friends.friends.cbegin(); it != friends.friends.cend(); ++it)
        {
            data += it->second.m_usrName + "\t" + it->second.m_wxName + "\t" + it->second.m_displayName + "\r\n";
        }
        writeFile(combinePath(m_outputPath, "Friends.txt"), data);
    }
    
#endif

    return true;
}

bool FriendsParser::parseRemark(const void *data, int length, Friend& f)
{
    RawMessage msg;
    if (!msg.merge(reinterpret_cast<const char *>(data), length))
    {
        return false;
    }
    
    std::string value;
    // Remark Name
    if (msg.parse("3", value))
    {
        f.setDisplayName(value);
    }
    if (f.isDisplayNameEmpty() && msg.parse("1", value))
    {
        f.setDisplayName(value);
    }
    if (msg.parse("2", value))
    {
        f.setWxName(value);
    }

    /*
    if (msg.parse("6", value))
    {
    }
    */
    
    if (m_detailedInfo)
    {
        // 8: Tags
        // 8: "18,42"
        f.clearTags();
        if (msg.parse("8", value))
        {
            std::vector<std::string> tags = split(value, ",");
            f.swapTags(tags);
        }
    }

    return true;
}

bool FriendsParser::parseAvatar(const void *data, int length, Friend& f)
{
    RawMessage msg;
    if (!msg.merge(reinterpret_cast<const char *>(data), length))
    {
        return false;
    }
    
    std::string value;
    if (msg.parse("2", value))
    {
        if (!Friend::isInvalidPortrait(value))
        {
            f.setPortrait(value);
        }
    }
    if (msg.parse("3", value))
    {
        if (!Friend::isInvalidPortrait(value))
        {
            f.setPortraitHD(value);
        }
    }

    return true;
}

bool FriendsParser::parseChatroom(const void *data, int length, Friend& f)
{
    RawMessage msg;
    if (!msg.merge(reinterpret_cast<const char *>(data), length))
    {
        return false;
    }
    
    std::string value;
    if (msg.parse("6", value))
    {
        parseMembers(value, f);
    }

    return true;
}

bool FriendsParser::parseFriendTags(ITunesDb *iTunesDb, const std::string& uidHash, std::map<uint64_t, std::string>& tags)
{
    std::string tagFilePath = "Documents/" + uidHash + "/contactlabel.list";
    tagFilePath = iTunesDb->findRealPath(tagFilePath);
    if (tagFilePath.empty())
    {
        return false;
    }
    
    std::vector<unsigned char> data;
    if (!readFile(tagFilePath, data))
    {
        return false;
    }
    
    plist_t node = NULL;
    plist_from_memory(reinterpret_cast<const char *>(&data[0]), static_cast<uint32_t>(data.size()), &node, NULL);
    if (NULL == node)
    {
        return false;
    }

    // std::unique_ptr<plist_t, decltype(::plist_free)> auotNode(node, plist_free);
    bool res = false;
    std::unique_ptr<void, decltype(&plist_free)> nodePtr(node, &plist_free);

    plist_t topNode = plist_access_path(node, 1, "$top");
    if (!PLIST_IS_DICT(topNode))
    {
        return false;
    }
    plist_t rootNode = plist_dict_get_item(topNode, "root");
    if (!PLIST_IS_UID(rootNode))
    {
        return false;
    }
    uint64_t topIdx = 0;
    plist_get_uid_val(rootNode, &topIdx);
    
    
    plist_t arrayNode = plist_access_path(node, 1, "$objects");
    
    plist_type pt  = plist_get_node_type(arrayNode);
    if (PLIST_IS_ARRAY(arrayNode))
    {
        plist_t keysAndObjectsNode = plist_array_get_item(arrayNode, (uint32_t)topIdx);
        plist_t keysNode = plist_dict_get_item(keysAndObjectsNode, "NS.keys");
        plist_t objectsNode = plist_dict_get_item(keysAndObjectsNode, "NS.objects");
        
        uint32_t numberOfKeys = plist_array_get_size(keysNode);
        uint32_t numberOfObjects = plist_array_get_size(objectsNode);
        
        uint32_t numberOfCount = std::min(numberOfKeys, numberOfObjects);
        uint64_t keyIdx = 0;
        uint64_t objectIdx = 0;
        uint64_t objValIdx = 0;
        uint64_t strLength = 0;
        uint64_t keyVal = 0;
        
        for (uint32_t idx = 0; idx < numberOfCount; ++idx)
        {
            plist_t keyIdxNode = plist_array_get_item(keysNode, idx);
            plist_t objectIdxNode = plist_array_get_item(objectsNode, idx);
            pt = plist_get_node_type(keyIdxNode);
            pt = plist_get_node_type(objectIdxNode);

            plist_get_uid_val(keyIdxNode, &keyIdx);
            plist_get_uid_val(objectIdxNode, &objectIdx);
            
            plist_t keyNode = plist_array_get_item(arrayNode, keyIdx);
            plist_t objectNode = plist_array_get_item(arrayNode, objectIdx);
            
            pt = plist_get_node_type(keyNode);
            pt = plist_get_node_type(objectNode);
            if (!PLIST_IS_UINT(keyNode))
            {
                // continue;
            }
            if (!PLIST_IS_DICT(objectNode))
            {
                continue;
            }
            
            plist_t objValIdxNode = plist_dict_get_item(objectNode, "m_nsName");
            if (!PLIST_IS_UID(objValIdxNode))
            {
                continue;
            }
            plist_get_uid_val(objValIdxNode, &objValIdx);
            
            plist_t objValNode = plist_array_get_item(arrayNode, (uint32_t)objValIdx);
            if (!PLIST_IS_STRING(objValNode))
            {
                continue;
            }

            plist_get_uint_val(keyNode, &keyVal);
            
            strLength = 0;
            const char* ptr = plist_get_string_ptr(objValNode, &strLength);
            
            std::string val;
            if (NULL != ptr && strLength > 0)
            {
                val.assign(ptr, strLength);
            }
            
            tags[keyVal] = val;
            
        }
    }
    
    return res;
}

WechatInfoParser::WechatInfoParser(ITunesDb *iTunesDb) : m_iTunesDb(iTunesDb)
{
}

bool WechatInfoParser::parse(WechatInfo& wechatInfo)
{
    wechatInfo.setOSVersion(m_iTunesDb->getIOSVersion());
    return parsePreferences(wechatInfo);
}

bool WechatInfoParser::parsePreferences(WechatInfo& wechatInfo)
{
    std::string preferencesPath = m_iTunesDb->findRealPath("Library/Preferences/com.tencent.xin.plist");
    if (preferencesPath.empty())
    {
        return false;
    }
    
    std::vector<unsigned char> data;
    if (!readFile(preferencesPath, data))
    {
        return false;
    }
    
    plist_t node = NULL;
    plist_from_memory(reinterpret_cast<const char *>(&data[0]), static_cast<uint32_t>(data.size()), &node, NULL);
    if (NULL == node)
    {
        return false;
    }
    
    plist_t startupVersions = plist_access_path(node, 1, "prevStartupVersions");
    if (NULL != startupVersions && PLIST_IS_ARRAY(startupVersions))
    {
        uint32_t startupVersionsSize = plist_array_get_size(startupVersions);
        if (startupVersionsSize > 0)
        {
            plist_t currentVersion = plist_array_get_item(startupVersions, startupVersionsSize - 1);
            if (NULL != currentVersion)
            {
                uint64_t versionLength = 0;
                const char* pVersion = plist_get_string_ptr(currentVersion, &versionLength);
                if (NULL != pVersion && versionLength > 0)
                {
                    std::string version;
                    version.assign(pVersion, versionLength);
                    wechatInfo.setVersion(version);
                }
            }
        }
    }
    
    plist_t cellDataVersion = plist_access_path(node, 1, "FrameCellDataVersion");
    if (NULL != cellDataVersion)
    {
        uint64_t versionLength = 0;
        const char* pVersion = plist_get_string_ptr(cellDataVersion, &versionLength);
        if (NULL != pVersion && versionLength > 0)
        {
            std::string cellDataVersion;
            cellDataVersion.assign(pVersion, versionLength);
            wechatInfo.setCellDataVersion(cellDataVersion);
        }
    }
    
    plist_free(node);
    
    return true;
}

SessionsParser::SessionsParser(ITunesDb *iTunesDb, ITunesDb *iTunesDbShare, const Friends& friends, const std::string& cellDataVersion, Logger* logger, bool detailedInfo/* = true*/) : m_iTunesDb(iTunesDb), m_iTunesDbShare(iTunesDbShare), m_friends(friends), m_cellDataVersion(cellDataVersion), m_detailedInfo(detailedInfo), m_logger(logger)
{
    if (cellDataVersion.empty())
    {
        m_cellDataVersion = "V";
    }
}

void SessionsParser::debugLog(const std::string& log)
{
    if (NULL != m_logger)
    {
        m_logger->debug(log);
    }
}

bool SessionsParser::parse(const Friend& user, std::vector<Session>& sessions)
{
    std::string usrNameHash = user.getHash();
    std::string userRoot = "Documents/" + usrNameHash;
    std::string sessionDbPath = m_iTunesDb->findRealPath(combinePath(userRoot, "session", "session.db"));
    if (sessionDbPath.empty())
    {
        return false;
    }

    sqlite3 *db = NULL;
    int rc = openSqlite3Database(sessionDbPath, &db);
    if (rc != SQLITE_OK)
    {
        sqlite3_close(db);
        return false;
    }
    
    std::string sql = "SELECT ConStrRes1,CreateTime,unreadcount,UsrName FROM SessionAbstract";

    sqlite3_stmt* stmt = NULL;
    rc = sqlite3_prepare_v2(db, sql.c_str(), (int)(sql.size()), &stmt, NULL);
    if (rc != SQLITE_OK)
    {
        std::string error = sqlite3_errmsg(db);
        sqlite3_close(db);
        return false;
    }

    while (sqlite3_step(stmt) == SQLITE_ROW)
    {
        const char *usrName = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 3));
        if (NULL == usrName/* || Session::isSubscription(usrName)*/)
        {
            continue;
        }

        std::vector<Session>::iterator it = sessions.emplace(sessions.cend(), &user);
        Session& session = (*it);

        session.setUsrName(usrName);
        session.setCreateTime(static_cast<unsigned int>(sqlite3_column_int(stmt, 1)));
        const char* extFileName = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
        if (NULL != extFileName)
        {
            session.setExtFileName(extFileName);
        }
        else
        {
            // Guess ext file name
            // /session/data/c3/2488b928e0bf604ec1cb02b53f18a7
            std::string relativePath = combinePath(userRoot, "session/data", session.getHash().substr(0, 2), session.getHash().substr(2));
            const ITunesFile* file = m_iTunesDb->findITunesFile(relativePath);
            if (NULL != file)
            {
                session.setExtFileName(file->relativePath.substr(userRoot.size())); // file->relativePath is formatted
            }
            
        }
        session.setUnreadCount(sqlite3_column_int(stmt, 2));
        
        const Friend* f = m_friends.getFriend(session.getHash());
        if (NULL != f)
        {
            it->update(*f);
        }
    }
    
    sqlite3_finalize(stmt);
    sqlite3_close(db);
    
    parseUniversalSessions(user, userRoot, sessions);

    // if (m_detailedInfo)
    {
        parseMessageDbs(user, userRoot, sessions);
    }
    
#if !defined(NDEBUG) || defined(DBG_PERF)
    std::set<std::string> displayNames;
#endif
    for (std::vector<Session>::iterator it = sessions.begin(); it != sessions.end(); )
    {
        if (!it->isExtFileNameEmpty())
        {
            parseCellData(userRoot, *it);
        }
#if !defined(NDEBUG) || defined(DBG_PERF)
        if (!it->isDisplayNameEmpty())
        {
            std::set<std::string>::iterator itDN = displayNames.find(it->getDisplayName());
            if (itDN == displayNames.end())
            {
                displayNames.insert(it->getDisplayName());
            }
            else
            {
                debugLog("Duplicate ChatGroup Name:" + it->getDisplayName() + "\t " + it->getUsrName());
            }
        }
#endif
        /*
        if (!it->isUsrNameEmpty() && it->isSubscription())
        {
            it = sessions.erase(it);
            continue;
        }
         */

        
        ++it;
    }
    
    // Check displayName and avatar
    std::string shareUserRoot = "share/" + usrNameHash;
    parseSessionsInGroupApp(shareUserRoot, sessions);

    int sessionId = 1;
    for (std::vector<Session>::iterator it = sessions.begin(); it != sessions.end(); ++it)
    {
        if (it->isUsrNameEmpty())
        {
            it->setEmptyUsrName("wxid_unknwn_" + std::to_string(sessionId++));
        }

        if (it->isDisplayNameEmpty() && !it->isMemberIdsEmpty())
        {
            // Combine the display name from member list
            debugLog("ChatGroup Name of " + it->getUsrName() + " is empty. Build it from members");
            parseDisplayNameFromMembers(user, *it);
        }
    }

#ifndef NDEBUG
    // Invalidate db path
    int cnt = 0;
    for (std::vector<Session>::const_iterator it = sessions.cbegin(); it != sessions.cend(); ++it)
    {
        if (it->isDbFileEmpty())
        {
            cnt++;
        }
    }
    if (cnt > 0)
    {
        // assert(false);
    }
#endif
    
#if !defined(NDEBUG) || defined(DBG_PERF)
    displayNames.clear();
    int emptyDNCount = 0;
    int duplicateDNCount = 0;
    for (std::vector<Session>::iterator it = sessions.begin(); it != sessions.end(); )
    {
        if (!it->isDisplayNameEmpty())
        {
            std::set<std::string>::iterator itDN = displayNames.find(it->getDisplayName());
            if (itDN == displayNames.end())
            {
                displayNames.insert(it->getDisplayName());
            }
            else
            {
                duplicateDNCount++;
            }
        }
        else
        {
            emptyDNCount++;
        }
        ++it;
    }
    
    debugLog("Duplicate ChatGroup Name:" + std::to_string(duplicateDNCount) + ", Empty ChatGroup Name:" + std::to_string(emptyDNCount));
#endif

    return true;
}

bool SessionsParser::parseDisplayNameFromMembers(const Friend& user, Session& session)
{
    std::string memberIds = session.getMemberIds();
    std::vector<std::string> members = memberIds.empty() ? session.getMemberUsrNames() : split(memberIds, ";");
    // std::vector<std::string displayName;
    for (auto it = members.begin(); it != members.end();)
    {
        if (user.getUsrName() == *it)
        {
            it = members.erase(it);
            continue;
        }
        
        const Friend* member = m_friends.getFriendByUid(*it);
        if (NULL != member)
        {
            std::string displayName = member->getDisplayName();
            it->swap(displayName);
        }
        
        ++it;
    }
    
    session.setDisplayName(join(members, ","));

    return true;
}

bool SessionsParser::parseUniversalSessions(const Friend& user, const std::string& userRoot, std::vector<Session>& sessions)
{
    SessionUsrNameCompare comp;
    std::sort(sessions.begin(), sessions.end(), comp);

    std::map<std::string, Session> newSessions;
    
    std::string items[] = {"BottleSession", "SubscribeSession", "SubscribeSessionList", "WASession"};
    size_t numberOfItems = sizeof(items) / sizeof(std::string);
    for (size_t idx = 0; idx < numberOfItems; ++idx)
    {
        std::string sessionDbPath = m_iTunesDb->findRealPath(combinePath(userRoot, "UniversalSession", items[idx], "session.db"));
        if (sessionDbPath.empty())
        {
            continue;
        }

        sqlite3 *db = NULL;
        int rc = openSqlite3Database(sessionDbPath, &db);
        if (rc != SQLITE_OK)
        {
            sqlite3_close(db);
            continue;
        }
        
        std::string sql = "SELECT sessionId,lastMsgUpdateTime,unreadCount FROM SessionTable";
        sqlite3_stmt* stmt = NULL;
        rc = sqlite3_prepare_v2(db, sql.c_str(), (int)(sql.size()), &stmt, NULL);
        if (rc != SQLITE_OK)
        {
            std::string error = sqlite3_errmsg(db);
            sqlite3_close(db);
            continue;
        }

        while (sqlite3_step(stmt) == SQLITE_ROW)
        {
            const char *usrNamePtr = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
            if (NULL == usrNamePtr/* || Session::isSubscription(usrName)*/)
            {
                continue;
            }
            std::string usrName = usrNamePtr;
            if (newSessions.find(usrName) != newSessions.cend())
            {
                continue;
            }
            
            std::vector<Session>::iterator it = std::lower_bound(sessions.begin(), sessions.end(), usrName, comp);
            if (it == sessions.end() || it->getUsrName() != usrName)
            {
                Session session(usrName, md5(usrName), &user);
                session.setUsrName(usrName);
                session.setLastMessageTime(static_cast<unsigned int>(sqlite3_column_int(stmt, 1)));
                session.setUnreadCount(sqlite3_column_int(stmt, 2));
                // /session/data/c3/2488b928e0bf604ec1cb02b53f18a7
                std::string relativePath = combinePath(userRoot, "session/data", session.getHash().substr(0, 2), session.getHash().substr(2));
                const ITunesFile* file = m_iTunesDb->findITunesFile(relativePath);
                if (NULL != file)
                {
                    session.setExtFileName(file->relativePath.substr(userRoot.size())); // file->relativePath is formatted
                }
                session.setDeleted(true);
                
                newSessions.insert(newSessions.end(), std::pair<std::string, Session>(usrName, session));
            }
        }
        
        sqlite3_finalize(stmt);
        sqlite3_close(db);
    }
    
    for (std::map<std::string, Session>::const_iterator it = newSessions.cbegin(); it != newSessions.cend(); ++it)
    {
        sessions.push_back(it->second);
    }
    
    return true;
}

bool SessionsParser::parseMessageDbs(const Friend& user, const std::string& userRoot, std::vector<Session>& sessions)
{
    SessionHashCompare comp;
    std::sort(sessions.begin(), sessions.end(), comp);

    MessageDbFilter filter(userRoot);
    ITunesFileVector dbs = m_iTunesDb->filter(filter);
    const ITunesFile* file = m_iTunesDb->findITunesFile(combinePath(userRoot, "DB", "MM.sqlite"));
    if (NULL != file)
    {
        dbs.push_back(const_cast<ITunesFile *>(file));
    }

    std::vector<Session> deletedSessions;
    std::vector<std::pair<std::string, int>> sessionIds;
    for (ITunesFilesConstIterator it = dbs.cbegin(); it != dbs.cend(); ++it)
    {
        std::string mmPath = m_iTunesDb->getRealPath(*it);
        parseMessageDb(user, mmPath, sessions, deletedSessions);
    }
    
    // Append deletedSessions at last as parseMessageDb needs SORTED sessions
    for (std::vector<Session>::iterator it = deletedSessions.begin(); it != deletedSessions.end(); ++it)
    {
        // /session/data/c3/2488b928e0bf604ec1cb02b53f18a7
        std::string relativePath = combinePath(userRoot, "/session/data/", it->getHash().substr(0, 2), it->getHash().substr(2));
        const ITunesFile* file = m_iTunesDb->findITunesFile(relativePath);
        if (NULL != file)
        {
            it->setExtFileName(file->relativePath); // it->relativePath is formatted
        }
        
        it->setDeleted(true);
        sessions.push_back(*it);
    }

    return true;
}

bool SessionsParser::parseMessageDb(const Friend& user, const std::string& mmPath, std::vector<Session>& sessions, std::vector<Session>& deletedSessions)
{
    sqlite3 *db = NULL;
    int rc = openSqlite3Database(mmPath, &db);
    if (rc != SQLITE_OK)
    {
        sqlite3_close(db);
        return false;
    }
    
    std::string sql = "SELECT name FROM sqlite_master WHERE type='table' ORDER BY name";

    sqlite3_stmt* stmt = NULL;
    rc = sqlite3_prepare_v2(db, sql.c_str(), (int)(sql.size()), &stmt, NULL);
    if (rc != SQLITE_OK)
    {
        std::string error = sqlite3_errmsg(db);
        sqlite3_close(db);
        return false;
    }
    
    SessionHashCompare comp;
    while (sqlite3_step(stmt) == SQLITE_ROW)
    {
        const unsigned char* pName = sqlite3_column_text(stmt, 0);
        if (pName == NULL)
        {
            continue;
        }
        std::string name = reinterpret_cast<const char*>(pName);
        // "^Chat_([0-9a-f]{32})$"
        if (startsWith(name, "Chat_"))
        {
            std::string chatId = name.substr(5);

            std::vector<Session>::iterator it = std::lower_bound(sessions.begin(), sessions.end(), chatId, comp);
            if (it != sessions.end() && it->getHash() == chatId)
            {
                int recordCount = 0;
                std::string sql2 = "SELECT COUNT(*) AS rc FROM " + name;
                sqlite3_stmt* stmt2 = NULL;
                rc = sqlite3_prepare_v2(db, sql2.c_str(), (int)(sql2.size()), &stmt2, NULL);
                if (rc == SQLITE_OK)
                {
                    it->setDbFile(mmPath);
                    
                    if (sqlite3_step(stmt2) == SQLITE_ROW)
                    {
                        recordCount = sqlite3_column_int(stmt2, 0);
                        it->setRecordCount(recordCount);
                    }
                    
                    sqlite3_finalize(stmt2);
                    
                    /*
                    uint32_t lastCreateTime = 0;
                    std::string sql3 = "SELECT MAX(CreateTime) AS lct FROM " + name;
                    sqlite3_stmt* stmt3 = NULL;
                    rc = sqlite3_prepare_v2(db, sql3.c_str(), (int)(sql3.size()), &stmt3, NULL);
                    if (rc == SQLITE_OK)
                    {
                        if (sqlite3_step(stmt3) == SQLITE_ROW)
                        {
                            lastCreateTime = sqlite3_column_int(stmt3, 0);
                        }
                        sqlite3_finalize(stmt3);
                    }

                    it = deletedSessions.emplace(deletedSessions.cend(), "", chatId, &user);
                    it->setDbFile(mmPath);
                    it->setLastMessageTime(lastCreateTime);
                    it->setRecordCount(recordCount);
                    */
                }
                
                sql2 = "SELECT CreateTime,Des,Message,Type FROM " + name + " ORDER BY CreateTime DESC LIMIT 1";
                rc = sqlite3_prepare_v2(db, sql2.c_str(), (int)(sql2.size()), &stmt2, NULL);
                if (rc == SQLITE_OK)
                {
                    if (sqlite3_step(stmt2) == SQLITE_ROW)
                    {
                        sqlite3_int64 lastCreateTime = sqlite3_column_int64(stmt2, 0);
                        int des = sqlite3_column_int(stmt2, 1);
                        const unsigned char *pMsg = sqlite3_column_text(stmt2, 2);
                        int type = sqlite3_column_int(stmt2, 3);
                        
                        it->setLastMessageTime((unsigned int)lastCreateTime);
                        if (NULL != pMsg)
                        {
                            std::string msg = (const char *)pMsg;
                            if (it->isChatroom())
                            {
                                if (des != 0)
                                {
                                    std::string::size_type enter = msg.find(":\n");
                                    if (enter != std::string::npos && enter + 2 < msg.size())
                                    {
                                        std::string senderId = msg.substr(0, enter);
                                        
                                        it->setLastMessageUsrName(senderId, m_friends);
                                        if (type == 1)
                                        {
                                            msg = msg.substr(enter + 2);
                                            it->setLastMessage(msg);
                                        }
                                        else
                                        {
                                            // it->setLastMessage("");
                                        }
                                    }
                                }
                                else
                                {
                                    // Me
                                    
                                    it->setLastMessageUsrName(user.getUsrName(), user.getDisplayName());
                                    if (type == 1)
                                    {
                                        it->setLastMessage(msg);
                                    }
                                    else
                                    {
                                        // it->setLastMessage("-");
                                    }
                                }
                            }
                            else
                            {
                                if (des != 0)
                                {
                                    it->setLastMessageUsrName(it->getUsrName(), m_friends);
                                }
                                else
                                {
                                    // Me
                                    it->setLastMessageUsrName(user.getUsrName(), user.getDisplayName());
                                }
                                if (type == 1)
                                {
                                    it->setLastMessage(msg);
                                }
                                else
                                {
                                    // it->setLastMessage("-");
                                }
                            }
                        }
                    }

                    sqlite3_finalize(stmt2);
                    
                }
            }
            else
            {
                // ASSERT (false)
            }
            
        }
    }
    
    sqlite3_finalize(stmt);
    sqlite3_close(db);
    
    return true;
}

bool SessionsParser::parseCellData(const std::string& userRoot, Session& session)
{
    std::string fileName = session.getExtFileName();
    if (startsWith(fileName, DIR_SEP) || startsWith(fileName, ALT_DIR_SEP))
    {
        fileName = fileName.substr(1);
    }
    std::string cellDataPath = combinePath(userRoot, fileName);
    fileName = m_iTunesDb->findRealPath(cellDataPath);
    
    if (fileName.empty())
    {
        return false;
    }

    RawMessage msg;
    if (!msg.mergeFile(fileName))
    {
        return false;
    }

    std::string value;
    int value2 = 0;
    if (msg.parse("1.1.1", value))
    {
        if (session.isUsrNameEmpty() && (session.isHashEmpty() || md5(value) == session.getHash()))
        {
            session.setUsrName(value);
        }
    }
    if (session.isMemberIdsEmpty() && msg.parse("1.3", value) && !value.empty())
    {
        session.setMemberIds(value);
    }
    if (msg.parse("1.1.6", value))
    {
        session.setDisplayName(value);
    }
    if (msg.parse("1.1.4", value))
    {
        if (session.isDisplayNameEmpty())
        {
            session.setDisplayName(value);
        }
    }
    if (msg.parse("1.1.14", value))
    {
        if (startsWith(value, "http://") || startsWith(value, "https://"))
        {
            session.setPortrait(value);
        }
    }
    if (msg.parse("1.5", value))
    {
        parseMembers(value, session);
    }
    if (msg.parse("2.7", value2))
    {
        // session.setLastMessageTime(static_cast<unsigned int>(value2));
    }
    if (msg.parse("2.2", value2))
    {
        if (session.getRecordCount() == 0)
        {
            session.setRecordCount(value2);
        }
    }
    
    std::string lastMsg;
    std::string lastMsgUser;
    bool result1 = msg.parse("2.11", lastMsg);
    bool result2 = msg.parse("2.10", lastMsgUser);
    if (!result2 || lastMsgUser.empty())
    {
        result2 = msg.parse("2.8", lastMsgUser);
    }
    if (result1 || result2)
    {
#ifndef NDEBUG
        if (startsWith(lastMsg, "17390608691"))
        {
            msg.parse("2.9", value);
            msg.parse("2.10", value);
        }
#endif
        
        // session.setLastMessage(lastMsg, lastMsgUser, friends);
    }
    // 9: "wxid_tub3kj534ntk12"
    //  10: "wxid_dsbf267m3a9o11"
    // if (msg.parse("2.9", lastMsgUser))
    {
        // session.setLastMessageUsrName(lastMsgUser, friends);
    }
    
    if (session.isDisplayNameEmpty())
    {
        SessionCellDataFilter filter(cellDataPath, m_cellDataVersion);
        ITunesFileVector items = m_iTunesDb->filter(filter);

        unsigned int lastModifiedTime = 0;
        for (ITunesFilesConstIterator it = items.cbegin(); it != items.cend(); ++it)
        {
            fileName = m_iTunesDb->getRealPath(*it);
            if (fileName.empty())
            {
                continue;
            }
            
            RawMessage msg2;
            if (!msg2.mergeFile(fileName))
            {
                continue;
            }
            std::string displayName;
            std::string msgTime;
            if (msg2.parse("10", value))
            {
                msgTime = value;
            }
            
            if (msg2.parse("7", value))
            {
                displayName = value;
            }
            
            unsigned int modifiedTime = 0;
            if (items.size() > 1)
            {
                modifiedTime = ITunesDb::parseModifiedTime((*it)->blob);
            }
            if (session.isDisplayNameEmpty() || (!displayName.empty() && modifiedTime > lastModifiedTime))
            {
                session.setDisplayName(displayName);
                lastModifiedTime = modifiedTime;
            }
        }
    }

    return true;
}

bool SessionsParser::parseSessionsInGroupApp(const std::string& userRoot, std::vector<Session>& sessions)
{
    std::map<std::string, Session*> sessionMap;
    for (std::vector<Session>::iterator it = sessions.begin(); it != sessions.end(); ++it)
    {
        if (!it->isUsrNameEmpty())
        {
            sessionMap.insert(sessionMap.cend(), std::make_pair<>(it->getUsrName(), &(*it)));
        }
    }
    
    SessionHashCompare comp;
    std::sort(sessions.begin(), sessions.end(), comp);
    
    std::string sessionDataArchivePath = m_iTunesDbShare->findRealPath(combinePath(userRoot, "session", "sessionData.archive"));
    if (!sessionDataArchivePath.empty())
    {
        std::vector<unsigned char> contents;
        if (readFile(sessionDataArchivePath, contents))
        {
            RawMessage msg;
            if (msg.merge(reinterpret_cast<const char *>(&contents[0]), static_cast<int>(contents.size())))
            {
                std::string value;
                if (msg.parse("1", value))
                {
                    uint32_t blockLen = 0;
                    const char * data = value.c_str();
                    const char * data1 = NULL;
                    while ((data1 = calcVarint32Ptr(data, value.c_str() + value.size(), &blockLen)) != NULL)
                    {
                        RawMessage msg2;
                        if (msg2.merge(data1, static_cast<int>(blockLen)))
                        {
                            std::string usrName;
                            if (msg2.parse("1", usrName))
                            {
                                Session* session = NULL;
                                std::map<std::string, Session*>::iterator it = sessionMap.find(usrName);
                                if (it != sessionMap.end())
                                {
                                    session = it->second;
                                }
                                else
                                {
                                    std::string uidHash = md5(usrName);
                                    std::vector<Session>::iterator it = std::lower_bound(sessions.begin(), sessions.end(), uidHash, comp);
                                    if (it != sessions.end() && it->getHash() == uidHash)
                                    {
                                        session = &(*it);
                                        if (it->isUsrNameEmpty())
                                        {
                                            it->setUsrName(usrName);
                                            sessionMap.insert(sessionMap.cend(), std::make_pair<>(usrName, session));
                                        }
                                    }
                                }
                                
                                if (NULL != session && session->isDisplayNameEmpty())
                                {
                                    std::string nameCand1;
                                    std::string nameCand2;
                                    if (msg2.parse("2", nameCand1))
                                    {
                                        // nameCand1 = value2;
                                    }
                                    if (!msg2.parse("3", nameCand2))
                                    {
                                        nameCand2 = "";
                                    }
                                    session->setDisplayName(nameCand2.empty() ? nameCand1 : nameCand2);
                                }
                            }
                        }
            
                        data = data1 + blockLen;
                    }
                }
            }
        }
    }
    
    std::string extraSessionDataArchivePath = m_iTunesDbShare->findRealPath(combinePath(userRoot, "session", "extraSessionExtraSessionData.archive"));
    if (!extraSessionDataArchivePath.empty())
    {
        std::vector<unsigned char> contents;
        if (readFile(extraSessionDataArchivePath, contents))
        {
            RawMessage msg;
            if (msg.merge(reinterpret_cast<const char *>(&contents[0]), static_cast<int>(contents.size())))
            {
                std::string value;
                if (msg.parse("1", value))
                {
                    uint32_t blockLen = 0;
                    const char * data = value.c_str();
                    const char * data1 = NULL;
                    while ((data1 = calcVarint32Ptr(data, value.c_str() + value.size(), &blockLen)) != NULL)
                    {
                        RawMessage msg2;
                        if (msg2.merge(data1, static_cast<int>(blockLen)))
                        {
                            std::string value2;
                            if (msg2.parse("1", value2))
                            {
                                Session* session = NULL;
                                std::map<std::string, Session*>::iterator it = sessionMap.find(value2);
                                if (it != sessionMap.end())
                                {
                                    session = it->second;
                                }
                                else
                                {
                                    std::string uidHash = md5(value2);
                                    std::vector<Session>::iterator it = std::lower_bound(sessions.begin(), sessions.end(), uidHash, comp);
                                    if (it != sessions.end() && it->getHash() == uidHash)
                                    {
                                        session = &(*it);
                                        if (it->isUsrNameEmpty())
                                        {
                                            it->setUsrName(value2);
                                            sessionMap.insert(sessionMap.cend(), std::make_pair<>(value2, session));
                                        }
                                    }
                                }
                                
                                if (NULL != session && session->isDisplayNameEmpty())
                                {
                                    std::string name;
                                    if (msg2.parse("2", value2))
                                    {
                                        name = value2;
                                    }
                                    if (!msg2.parse("3", value2))
                                    {
                                        value2 = "";
                                    }
                                    session->setDisplayName(value2.empty() ? name : value2);
                                }
                            }
                        }
            
                        data = data1 + blockLen;
                    }
                }
            }
        }
    }
    
    // copy avatar
    for (std::vector<Session>::iterator it = sessions.begin(); it != sessions.end(); ++it)
    {
        std::string avatarPath = m_iTunesDbShare->findRealPath(combinePath(userRoot, "session", "headImg", it->getHash() + ".pic"));
        if (!avatarPath.empty() && !Friend::isDefaultAvatar(avatarPath))
        {
            it->setPortrait("file://" + avatarPath);
        }
    }

    return true;
}

SessionParser::SessionParser(const ExportOption& options) : m_options(options)
{
}

SessionParser::MessageEnumerator* SessionParser::buildMsgEnumerator(const Session& session, uint64_t minId)
{
    return new MessageEnumerator(session, m_options, minId);
}

uint32_t SessionParser::calcNumberOfMessages(const Session& session, uint64_t minId)
{
    sqlite3* db = NULL;
    int rc = openSqlite3Database(session.getDbFile(), &db);
    if (rc != SQLITE_OK)
    {
        if (NULL != db)
        {
            sqlite3_close(db);
            db = NULL;
        }
        return 0;
    }
    
    std::string sql = "SELECT COUNT(MesLocalID) FROM Chat_" + session.getHash() + " WHERE MesLocalID>" + std::to_string(minId);
    
    sqlite3_stmt* stmt = NULL;
    rc = sqlite3_prepare_v2(db, sql.c_str(), (int)(sql.size()), &stmt, NULL);
    if (rc != SQLITE_OK)
    {
        sqlite3_close(db);
        db = NULL;
        return 0;
    }
    
    uint32_t recordCount = 0;
    if (sqlite3_step(stmt) == SQLITE_ROW)
    {
        recordCount = (uint32_t)sqlite3_column_int64(stmt, 0);
    }
    if (NULL != stmt) sqlite3_finalize(stmt);
    if (NULL != db) sqlite3_close(db);
    
    return recordCount;
}

struct MSG_ENUMERATOR_CONTEXT
{
    sqlite3* db;
    sqlite3_stmt* stmt;
    
    MSG_ENUMERATOR_CONTEXT(sqlite3* d, sqlite3_stmt* s) : db(d), stmt(s)
    {
        
    }
    
    ~MSG_ENUMERATOR_CONTEXT()
    {
        if (NULL != stmt) sqlite3_finalize(stmt);
        if (NULL != db) sqlite3_close(db);
    }
};

SessionParser::MessageEnumerator::MessageEnumerator(const Session& session, const ExportOption& options, int64_t minId)
{
    MSG_ENUMERATOR_CONTEXT* context = new MSG_ENUMERATOR_CONTEXT(NULL, NULL);
    m_context = context;
    
    int rc = openSqlite3Database(session.getDbFile(), &(context->db));
    if (rc != SQLITE_OK)
    {
        sqlite3_close(context->db);
        context->db = NULL;
        return;
    }
    
    std::string sql = "SELECT CreateTime,Des,MesLocalID,Message,MesSvrID,Status,TableVer,Type,WCDB_CT_Message FROM Chat_" + session.getHash();
    if (minId > 0)
    {
        // Incremental Exporting
        sql += " WHERE MesLocalID>" + std::to_string(minId);
    }
    sql += " ORDER BY CreateTime";
    if (options.isDesc())
    {
        sql += " DESC";
    }
    
    rc = sqlite3_prepare_v2(context->db, sql.c_str(), (int)(sql.size()), &(context->stmt), NULL);
    if (rc != SQLITE_OK)
    {
        sqlite3_close(context->db);
        context->db = NULL;
        return;
    }
}

SessionParser::MessageEnumerator::~MessageEnumerator()
{
    if (NULL != m_context)
    {
        MSG_ENUMERATOR_CONTEXT* context = reinterpret_cast<MSG_ENUMERATOR_CONTEXT *>(m_context);
        if (NULL != context)
        {
            delete context;
        }
        m_context = NULL;
    }
}

bool SessionParser::MessageEnumerator::isInvalid() const
{
    if (NULL != m_context)
    {
        const MSG_ENUMERATOR_CONTEXT* context = reinterpret_cast<const MSG_ENUMERATOR_CONTEXT *>(m_context);
        if (NULL != context)
        {
            return NULL != context->db && NULL != context->stmt;
        }
    }
    
    return false;
}

bool SessionParser::MessageEnumerator::nextMessage(WXMSG& msg)
{
    if (NULL == m_context)
    {
        return NULL;
    }
        
    MSG_ENUMERATOR_CONTEXT* context = reinterpret_cast<MSG_ENUMERATOR_CONTEXT *>(m_context);
    if (NULL == context || NULL == context->db || NULL == context->stmt)
    {
        return false;
    }
    
    if (sqlite3_step(context->stmt) == SQLITE_ROW)
    {
        msg.createTime = (unsigned int)sqlite3_column_int(context->stmt, 0);
        msg.des = sqlite3_column_int(context->stmt, 1);
        msg.msgIdValue = sqlite3_column_int64(context->stmt, 2);
        msg.msgId = std::to_string(msg.msgIdValue);
        msg.content.clear();

        const void* blob = sqlite3_column_blob(context->stmt, 3);
        int blobLen = sqlite3_column_bytes(context->stmt, 3);
        if (blob != NULL && blobLen > 0)
        {
            int compressionType = (sqlite3_column_type(context->stmt, 8) == SQLITE_NULL) ? 0 : sqlite3_column_int(context->stmt, 8);
            msg.content = decodeMessageContent(blob, static_cast<size_t>(blobLen), compressionType);
        }
        msg.msgSvrId = (sqlite_uint64)sqlite3_column_int64(context->stmt, 4);
        msg.status = sqlite3_column_int(context->stmt, 5);
        msg.tableVersion = sqlite3_column_int(context->stmt, 6);
        msg.type = sqlite3_column_int(context->stmt, 7);
        
        return true;
    }
    
    return false;
}
