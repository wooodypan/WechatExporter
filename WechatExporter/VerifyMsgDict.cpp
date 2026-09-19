//
//  VerifyMsgDict.cpp
//  WechatExporter
//
//  作用：帮你判断"手上的字典文件能不能解开微信库里那些压缩消息"。
//  微信会把一部分消息体用 zstd + 自带训练字典压缩后存进 Chat_xxx 表，
//  压缩帧头里写着字典编号（DictID，iOS 微信 8.0.x 实测都是 5）。
//  没有同编号的字典，这些消息永远解不开，导出时正文会显示成
//  "[内容不完整·缺微信压缩字典] ..." 或 "[内容无法还原·缺微信压缩字典]"
//  （这两个文案定义在 core/WechatCompressedText.h，别在别处再抄一份）。
//
//  用法：
//    ./verify_msgdict <字典文件> <sqlite 数据库> [表名] [--selftest]
//    ./verify_msgdict --selftest          # 只用内置样本自测，不读数据库
//
//  编译（macOS，用 Homebrew 的 zstd）：
//    c++ -std=c++11 -I/opt/homebrew/include -o /tmp/verify_msgdict \
//        WechatExporter/VerifyMsgDict.cpp -L/opt/homebrew/lib -lzstd -lsqlite3
//
//  注：解压用的 API 调用顺序和 core/WechatParser.cpp 里保持一致，
//      所以这个工具的结论可以直接代表导出程序的行为。
//

// ZSTD_createDDict_advanced / ZDICT_trainFromBuffer 都在"静态链接专用"区里，要先定义这个宏
#define ZSTD_STATIC_LINKING_ONLY
#include <zstd.h>
#include <zdict.h>

#include <sqlite3.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <string>
#include <vector>

// 和 core/WechatParser.cpp 里保持一致：微信消息字典编号
static const unsigned WECHAT_MSG_DICT_ID = 5;

struct LoadedDict
{
    ZSTD_DDict* ddict;
    unsigned dictId;        // 格式化字典用文件里的编号；裸字典用我们指定的编号
    bool formatted;         // 文件里是否带 zstd 字典头

    LoadedDict() : ddict(NULL), dictId(0), formatted(false) {}
};

// 加载字典文件，规则和导出程序完全一致：
// 先按"带头的标准字典"加载；文件没有头就按"裸字典"加载，编号用 assumedDictId（默认 5）。
static bool loadDict(const std::string& path, unsigned assumedDictId, LoadedDict& out)
{
    std::ifstream input(path.c_str(), std::ios::binary);
    if (!input)
    {
        std::cerr << "打不开字典文件: " << path << std::endl;
        return false;
    }

    std::vector<unsigned char> data((std::istreambuf_iterator<char>(input)),
                                    std::istreambuf_iterator<char>());
    if (data.size() < 8)
    {
        std::cerr << "字典文件太小（" << data.size() << " 字节）" << std::endl;
        return false;
    }

    std::printf("字典文件: %s (%zu 字节)\n", path.c_str(), data.size());
    std::printf("  前 16 字节: ");
    for (size_t i = 0; i < 16 && i < data.size(); ++i)
    {
        std::printf("%02x", data[i]);
    }
    std::printf("\n");

    // zstd 字典的魔数（小端写法就是 37 A4 30 EC）
    const bool hasMagic = (data.size() >= 4 &&
                           data[0] == 0x37 && data[1] == 0xA4 &&
                           data[2] == 0x30 && data[3] == 0xEC);

    ZSTD_DDict* ddict = ZSTD_createDDict(data.data(), data.size());
    unsigned dictId = (NULL != ddict) ? ZSTD_getDictID_fromDDict(ddict) : 0;

    if (NULL != ddict && 0 == dictId)
    {
        ZSTD_freeDDict(ddict);
        ddict = NULL;
    }

    if (NULL != ddict)
    {
        out.ddict = ddict;
        out.dictId = dictId;
        out.formatted = true;
        std::printf("  => 标准 zstd 字典，DictID=%u%s\n", dictId,
                    hasMagic ? "" : "（注意：开头没有字典魔数，但 zstd 能识别）");
        return true;
    }

    dictId = (assumedDictId != 0) ? assumedDictId : WECHAT_MSG_DICT_ID;
    ddict = ZSTD_createDDict_advanced(data.data(), data.size(),
                                      ZSTD_dlm_byCopy, ZSTD_dct_rawContent, ZSTD_defaultCMem);
    if (NULL == ddict)
    {
        std::cerr << "  => 这个文件既不是标准 zstd 字典，也不能当裸字典用（解密没成功？还是文件下错了？）" << std::endl;
        return false;
    }

    out.ddict = ddict;
    out.dictId = dictId;
    out.formatted = false;
    std::printf("  => 裸字典（没有字典头），按 DictID=%u 登记\n", dictId);
    return true;
}

// 解析 zstd 帧头，取出 DictID（不依赖 zstd 库，用来统计库里到底要哪份字典）
static unsigned frameDictId(const unsigned char* data, size_t size)
{
    if (size < 6 || data[0] != 0x28 || data[1] != 0xB5 || data[2] != 0x2F || data[3] != 0xFD)
    {
        return 0;
    }

    const unsigned char fhd = data[4];
    const bool singleSegment = ((fhd >> 5) & 1) != 0;
    const size_t dictIdSize = (size_t)(1 << (fhd & 3)) / 2;      // 0/1/2/4 字节
    size_t offset = 5;
    if (!singleSegment)
    {
        offset += 1;     // 有 Window Descriptor
    }
    if (size < offset + dictIdSize)
    {
        return 0;
    }

    unsigned id = 0;
    for (size_t i = 0; i < dictIdSize; ++i)
    {
        id |= ((unsigned)data[offset + i]) << (8 * i);
    }
    return id;
}

// 用字典解压一段数据，返回解压后的字节（失败返回空）
static std::string decompressWithDict(const void* content, size_t size, ZSTD_DDict* ddict)
{
    ZSTD_DCtx* dctx = ZSTD_createDCtx();
    if (NULL == dctx)
    {
        return "";
    }

    std::string output;
    unsigned long long decompSize = ZSTD_getFrameContentSize(content, size);
    if (decompSize != ZSTD_CONTENTSIZE_ERROR && decompSize != ZSTD_CONTENTSIZE_UNKNOWN && decompSize > 0)
    {
        std::vector<char> buf((size_t)decompSize);
        size_t result = ZSTD_decompress_usingDDict(dctx, buf.data(), buf.size(),
                                                   (const char*)content, size, ddict);
        if (!ZSTD_isError(result))
        {
            output.assign(buf.data(), result);
        }
    }

    if (output.empty() && !ZSTD_isError(ZSTD_DCtx_refDDict(dctx, ddict)))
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

    ZSTD_freeDCtx(dctx);
    return output;
}

// 自测：临时训练一份字典，用它压一条消息，再解回来。
// 目的是确认"字典 -> 压缩帧 -> 按 DictID 找到字典 -> 解压"这条链路本身是通的。
static int selfTest()
{
    std::printf("=== 自测：训练一份字典并跑通压缩/解压链路 ===\n");

    std::vector<std::string> samples;
    for (int i = 0; i < 300; ++i)
    {
        char buffer[256];
        std::snprintf(buffer, sizeof(buffer),
                      "wxid_test%03d:\n<msg><appmsg><title>培训App 第 %d 条测试消息</title>"
                      "<des>课程的完成标准有哪一些，需要看得见进度和课后考试成绩</des></appmsg></msg>",
                      i, i);
        samples.push_back(buffer);
    }

    std::vector<size_t> sampleSizes;
    std::string joined;
    for (size_t i = 0; i < samples.size(); ++i)
    {
        sampleSizes.push_back(samples[i].size());
        joined += samples[i];
    }

    std::vector<char> dictBuffer(8192);
    size_t dictSize = ZDICT_trainFromBuffer(dictBuffer.data(), dictBuffer.size(), joined.data(),
                                            sampleSizes.data(), (unsigned)sampleSizes.size());
    if (ZDICT_isError(dictSize))
    {
        std::cerr << "训练字典失败: " << ZDICT_getErrorName(dictSize) << std::endl;
        return 1;
    }

    ZSTD_DDict* ddict = ZSTD_createDDict(dictBuffer.data(), dictSize);
    const unsigned dictId = (NULL != ddict) ? ZSTD_getDictID_fromDDict(ddict) : 0;
    std::printf("训练出的字典: %zu 字节, DictID=%u\n", dictSize, dictId);

    const std::string plain = "wxid_sxnwqa0h8q0d22:\n好，我等晚上研究研究";
    std::vector<char> compressed(1024);
    size_t compressedSize = ZSTD_compress_usingDict(ZSTD_createCCtx(), compressed.data(), compressed.size(),
                                                    plain.data(), plain.size(), dictBuffer.data(), dictSize, 5);
    const unsigned needed = frameDictId((const unsigned char*)compressed.data(), compressedSize);
    std::printf("压缩后的帧: %zu 字节, 帧里要求的 DictID=%u\n", compressedSize, needed);

    const std::string decoded = decompressWithDict(compressed.data(), compressedSize, ddict);
    std::printf("解压结果: [%s]\n", decoded.c_str());

    const bool ok = (decoded == plain) && (needed == dictId) && (dictId != 0);
    std::printf("%s\n\n", ok ? "自测通过：链路没问题。" : "自测失败！");
    return ok ? 0 : 1;
}

int main(int argc, char** argv)
{
    if (argc < 2)
    {
        std::printf("用法: %s <字典文件> <sqlite 数据库> [表名]\n", argv[0]);
        std::printf("      %s --selftest\n", argv[0]);
        return 1;
    }

    if (std::strcmp(argv[1], "--selftest") == 0)
    {
        return selfTest();
    }

    LoadedDict dict;
    if (!loadDict(argv[1], WECHAT_MSG_DICT_ID, dict))
    {
        return 1;
    }

    if (argc < 3)
    {
        std::printf("（没有给数据库，跳过真实数据的校验）\n");
        if (NULL != dict.ddict) ZSTD_freeDDict(dict.ddict);
        return 0;
    }

    sqlite3* db = NULL;
    if (sqlite3_open_v2(argv[2], &db, SQLITE_OPEN_READONLY, NULL) != SQLITE_OK)
    {
        std::cerr << "打不开数据库: " << argv[2] << std::endl;
        return 1;
    }

    // 找表名：默认挑第一张 Chat_ 开头的表
    std::string table = (argc >= 4) ? argv[3] : "";
    if (table.empty())
    {
        sqlite3_stmt* stmt = NULL;
        if (sqlite3_prepare_v2(db, "SELECT name FROM sqlite_master WHERE type='table' AND name LIKE 'Chat\\_%' ESCAPE '\\'",
                               -1, &stmt, NULL) == SQLITE_OK)
        {
            if (sqlite3_step(stmt) == SQLITE_ROW)
            {
                table = (const char*)sqlite3_column_text(stmt, 0);
            }
            sqlite3_finalize(stmt);
        }
    }
    if (table.empty())
    {
        std::cerr << "没找到 Chat_ 开头的消息表" << std::endl;
        return 1;
    }

    std::printf("=== 检查表 %s 里的压缩消息 ===\n", table.c_str());

    sqlite3_stmt* stmt = NULL;
    const std::string sql = "SELECT Message FROM " + table + " WHERE typeof(Message)='blob'";
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, NULL) != SQLITE_OK)
    {
        std::cerr << "查询失败: " << sqlite3_errmsg(db) << std::endl;
        return 1;
    }

    std::map<unsigned, size_t> neededDicts;      // 帧里要求的 DictID -> 条数
    size_t total = 0;
    size_t decoded = 0;
    std::string sample;

    while (sqlite3_step(stmt) == SQLITE_ROW)
    {
        const void* blob = sqlite3_column_blob(stmt, 0);
        const int size = sqlite3_column_bytes(stmt, 0);
        if (NULL == blob || size <= 0)
        {
            continue;
        }

        ++total;
        const unsigned id = frameDictId((const unsigned char*)blob, (size_t)size);
        neededDicts[id] += 1;

        if (id == dict.dictId)
        {
            const std::string text = decompressWithDict(blob, (size_t)size, dict.ddict);
            if (!text.empty())
            {
                ++decoded;
                if (sample.empty())
                {
                    const size_t preview = std::min<size_t>(text.size(), 160);
                    sample = text.substr(0, preview);
                }
            }
        }
    }
    sqlite3_finalize(stmt);
    sqlite3_close(db);

    std::printf("压缩消息共 %zu 条，按帧里要求的字典编号统计：\n", total);
    for (std::map<unsigned, size_t>::const_iterator it = neededDicts.begin(); it != neededDicts.end(); ++it)
    {
        std::printf("  DictID=%-8u %zu 条%s\n", it->first, it->second,
                    (it->first == dict.dictId) ? "   <-- 你手上的字典就是这个编号" : "");
    }

    std::printf("用当前字典成功解压: %zu / %zu\n", decoded, total);
    if (!sample.empty())
    {
        std::printf("解压样例: %s\n", sample.c_str());
        std::printf("结论: 这份字典可用，放到 res/zstd/ 目录（或设 WECHAT_ZSTD_DICT 环境变量）后重新导出即可。\n");
    }
    else
    {
        std::printf("结论: 这份字典解不开库里的消息 —— 编号对不上（或根本不是这份数据用的字典）。\n");
    }

    if (NULL != dict.ddict)
    {
        ZSTD_freeDDict(dict.ddict);
    }
    return 0;
}
