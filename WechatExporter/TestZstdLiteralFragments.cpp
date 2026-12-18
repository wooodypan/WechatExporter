//
//  TestZstdLiteralFragments.cpp
//  WechatExporter
//
//  独立小测试：验证 extractZstdLiteralFragments（定义在 core/ZstdLiteralRecovery.h）
//  能不能从"缺字典、解不开"的 zstd 帧里，把不依赖字典的明文片段正确抠出来。
//
//  用例分两组：
//    A. 真实数据 —— 直接来自项目根目录那个微信测试库里 MemLocalID 命中的压缩消息，
//       帧和期望值都用十六进制写死（避免 C++ 里 "\xHH" 后面紧跟十六进制字符被贪婪解析的坑）。
//       这些帧的期望值是跟一份独立的 Python 参考实现逐条对拍过的。
//    B. 手工构造 —— 专门覆盖真实数据里没出现的分支：RLE 字面量、2/3 字节的字面量头、
//       霍夫曼字面量（抠不出来）、保留块类型、帧被截断、带 Window_Descriptor 的帧等等。
//
//  编译运行（macOS，这个头文件刻意不依赖任何第三方库，所以不用加别的 -I）：
//    c++ -std=c++11 -IWechatExporter/core \
//        -o /tmp/test_litfrag WechatExporter/TestZstdLiteralFragments.cpp && /tmp/test_litfrag
//
//  注意：本文件没有加入 Xcode 工程，只作为开发期自测用。
//

#include "ZstdLiteralRecovery.h"

#include <cstdio>
#include <iostream>
#include <string>

static int g_failed = 0;

// 十六进制字符串 -> 原始字节。用例表里的帧和期望值都用 hex 存，读进来要转回字节。
static std::string fromHex(const std::string& hex)
{
    std::string out;
    out.reserve(hex.size() / 2);
    for (size_t i = 0; i + 1 < hex.size(); i += 2)
    {
        unsigned value = 0;
        std::sscanf(hex.substr(i, 2).c_str(), "%02X", &value);
        out.push_back(static_cast<char>(value));
    }
    return out;
}

// 原始字节 -> 十六进制字符串（打印失败用例时用，避免二进制把终端刷花）
static std::string toHex(const std::string& data)
{
    static const char* kDigits = "0123456789ABCDEF";
    std::string out;
    out.reserve(data.size() * 2);
    for (size_t i = 0; i < data.size(); ++i)
    {
        const unsigned char c = static_cast<unsigned char>(data[i]);
        out.push_back(kDigits[c >> 4]);
        out.push_back(kDigits[c & 0x0F]);
    }
    return out;
}

// 一条用例：
//   name           用例说明
//   frameHex       压缩帧（十六进制）
//   expectFragHex  期望抠出的明文片段（十六进制）；传 NULL 表示"应该一点都抠不出来"
//   expectUnrec    期望"有字面量是霍夫曼编码、取不到"
static void check(const char* name, const char* frameHex, const char* expectFragHex, bool expectUnrec)
{
    const std::string frame = fromHex(frameHex);
    const std::string expectFrag = (NULL == expectFragHex) ? std::string() : fromHex(expectFragHex);

    std::string frag;
    bool unrec = false;
    const bool ok = extractZstdLiteralFragments(frame.data(), frame.size(), frag, unrec);

    const bool expectOk = !expectFrag.empty();
    const bool okMatch = (ok == expectOk);
    const bool fragMatch = (frag == expectFrag);
    const bool unrecMatch = (unrec == expectUnrec);

    if (okMatch && fragMatch && unrecMatch)
    {
        std::cout << "  [PASS] " << name << std::endl;
        return;
    }

    ++g_failed;
    std::cout << "  [FAIL] " << name << std::endl;
    std::cout << "         返回值=" << (ok ? "true" : "false")
              << " 期望=" << (expectOk ? "true" : "false") << std::endl;
    std::cout << "         片段 实际 hex=[" << toHex(frag) << "]" << std::endl;
    std::cout << "         片段 期望 hex=[" << toHex(expectFrag) << "]" << std::endl;
    std::cout << "         含不可还原字面量 实际=" << (unrec ? "true" : "false")
              << " 期望=" << (expectUnrec ? "true" : "false") << std::endl;
}

// 校验"体检报告"：字面量属于哪一类、里面有几种块、带几条复制指令。
// 这些数字决定了上层能给用户什么提示（比如"码表在块里，还有救"和"码表在字典里，必须有字典"），
// 所以值得单独立用例锁住。
static void checkInfo(const char* name, const char* frameHex,
                      size_t expectRaw, size_t expectRle, size_t expectHuffBlock,
                      size_t expectHuffDict, size_t expectSeq)
{
    const std::string frame = fromHex(frameHex);

    std::string frag;
    bool unrec = false;
    ZstdLiteralRecoveryInfo info;
    extractZstdLiteralFragments(frame.data(), frame.size(), frag, unrec, &info);

    const bool ok = (info.rawBlockCount == expectRaw &&
                     info.rleBlockCount == expectRle &&
                     info.huffmanInBlockCount == expectHuffBlock &&
                     info.huffmanInDictCount == expectHuffDict &&
                     info.sequenceCount == expectSeq);
    if (ok)
    {
        std::cout << "  [PASS] " << name << std::endl;
        return;
    }

    ++g_failed;
    std::cout << "  [FAIL] " << name << std::endl;
    std::cout << "         Raw 块    实际=" << info.rawBlockCount << " 期望=" << expectRaw << std::endl;
    std::cout << "         RLE 块    实际=" << info.rleBlockCount << " 期望=" << expectRle << std::endl;
    std::cout << "         块内霍夫曼 实际=" << info.huffmanInBlockCount << " 期望=" << expectHuffBlock << std::endl;
    std::cout << "         字典霍夫曼 实际=" << info.huffmanInDictCount << " 期望=" << expectHuffDict << std::endl;
    std::cout << "         复制指令数 实际=" << info.sequenceCount << " 期望=" << expectSeq << std::endl;
}

// 校验"这段字节看起来像不像明文片段"：控制字符占比不超过 10% 才算。
static void checkLooksPlain(const char* name, const std::string& text, bool expect)
{
    const bool got = looksLikePlainFragment(text);
    if (got == expect)
    {
        std::cout << "  [PASS] " << name << std::endl;
        return;
    }

    ++g_failed;
    std::cout << "  [FAIL] " << name
              << "  实际=" << (got ? "true" : "false")
              << " 期望=" << (expect ? "true" : "false") << std::endl;
}

// 真实数据用例表：{ 用例名, 帧(hex), 期望片段(hex), 是否含不可还原字面量 }
// 帧全部取自 Chat_bebdee1d36ffccd14ce91b10850b8c82，期望值来自独立的 Python 参考实现。
struct LiteralCase
{
    const char* name;
    const char* frameHex;
    const char* expectFragHex;
    bool expectUnrecoverable;
};

static const LiteralCase kRealCases[] =
{
    // 用户报的那条：MesSvrID=4603027869624605596（跟 MesLocalID=404 是同一帧）
    // 帧里仅有的明文片段是发送者 wxid 和表情名。真实解压结果应为
    // "wxid_sxnwqa0h8q0d22:\n[抠鼻]"，缺字典时至少能看到 "sxnwqa0h8q0d抠鼻]"。
    // MesSvrID=4603027869624605596  期望片段: sxnwqa0h8q0d抠鼻]
    { "真实数据 MesSvrID=4603027869624605596",
      "28B52FFD21052D0501009873786E777161306838713064E68AA0E9BCBB5D03FC1B464FD4EEB4F04A4101",
      "73786E777161306838713064E68AA0E9BCBB5D", false },
    // MesLocalID=323  期望片段: sxnwqa0h8q0d22:\n两个人。
    { "真实数据 MesLocalID=323",
      "28B52FFD2105302D0100E073786E77716130683871306432323A0AE4B8A4E4B8AAE4BABAE3808202FCE8737A7A82F3",
      "73786E77716130683871306432323A0AE4B8A4E4B8AAE4BABAE38082", false },
    // MesLocalID=404  期望片段: sxnwqa0h8q0d抠鼻]
    { "真实数据 MesLocalID=404",
      "28B52FFD21052D0501009873786E777161306838713064E68AA0E9BCBB5D03FC1B464FD4EEB4F04A4101",
      "73786E777161306838713064E68AA0E9BCBB5D", false },
    // MesLocalID=549  期望片段: sxnwqa0h8q0d22:\n你来了打个卡，想跑哪，[抠鼻]
    { "真实数据 MesLocalID=549",
      "28B52FFD210554350200940373786E77716130683871306432323A0AE4BDA0E69DA5E4BA86E68993E4B8AAE58DA1EFBC8CE683B3E8B791E593AAEFBC8C5BE68AA0E9BCBB5D03FC9B01CD99733A8859C0",
      "73786E77716130683871306432323A0AE4BDA0E69DA5E4BA86E68993E4B8AAE58DA1EFBC8CE683B3E8B791E593AAEFBC8C5BE68AA0E9BCBB5D", false },
    // MesLocalID=568  期望片段: sxnwqa0h8q0d22:\n我刚问别的项目组，好像都不考虑[破涕为笑]
    { "真实数据 MesLocalID=568",
      "28B52FFD21056CB50200B40473786E77716130683871306432323A0AE68891E5889AE997AEE588ABE79A84E9A1B9E79BAEE7BB84EFBC8CE5A5BDE5838FE983BDE4B88DE88083E899915BE7A0B4E6B695E4B8BAE7AC915D02FC4B949DDEF0B43E",
      "73786E77716130683871306432323A0AE68891E5889AE997AEE588ABE79A84E9A1B9E79BAEE7BB84EFBC8CE5A5BDE5838FE983BDE4B88DE88083E899915BE7A0B4E6B695E4B8BAE7AC915D", false },
    // MesLocalID=572  期望片段: sxnwqa0h8q0d破涕为笑]
    { "真实数据 MesLocalID=572",
      "28B52FFD21054D350100C873786E777161306838713064E7A0B4E6B695E4B8BAE7AC915D03FCA3253D51E4D3D3CD6205",
      "73786E777161306838713064E7A0B4E6B695E4B8BAE7AC915D", false },
    // MesLocalID=640  期望片段: :\n{"msgLocalID":424,"GroupID":"56033599672","glastmsgC":"语音通话已经结束"}
    { "真实数据 MesLocalID=640",
      "28B52FFD2105945D030034053A0A7B226D73674C6F63616C4944223A3432342C2247726F75704944223A223536303333353939363732222C22676C6173746D736743223A22E8AFADE99FB3E9809AE8AF9DE5B7B2E7BB8FE7BB93E69D9F227D06FC2C50DAA6EB93F4E32221AB2DF15CAE49D9D3EC20",
      "3A0A7B226D73674C6F63616C4944223A3432342C2247726F75704944223A223536303333353939363732222C22676C6173746D736743223A22E8AFADE99FB3E9809AE8AF9DE5B7B2E7BB8FE7BB93E69D9F227D", false },
    // MesLocalID=687  期望片段: sxnwqa0h8q0d抠鼻]
    { "真实数据 MesLocalID=687",
      "28B52FFD21052D0501009873786E777161306838713064E68AA0E9BCBB5D03FC1B464FD4EEB4F04A4101",
      "73786E777161306838713064E68AA0E9BCBB5D", false },
    // MesLocalID=692  期望片段: sxnwqa0h8q0d抠鼻]
    { "真实数据 MesLocalID=692",
      "28B52FFD21052D0501009873786E777161306838713064E68AA0E9BCBB5D03FC1B464FD4EEB4F04A4101",
      "73786E777161306838713064E68AA0E9BCBB5D", false },
    // MesLocalID=746  期望片段: sxnwqa0h8q0d22:\n那我俩，请两天假，然后其中一天，你们给打卡，补今天的。[抠鼻]
    { "真实数据 MesLocalID=746",
      "28B52FFD210590D50300940673786E77716130683871306432323A0AE982A3E68891E4BFA9EFBC8CE8AFB7E4B8A4E5A4A9E58187EFBC8CE784B6E5908EE585B6E4B8ADE4B880E5A4A9EFBC8CE4BDA0E4BBACE7BB99E68993E58DA1EFBC8CE8A1A5E4BB8AE5A4A9E79A84E380825BE68AA0E9BCBB5D04FC9B0102FAD524D985D305134005",
      "73786E77716130683871306432323A0AE982A3E68891E4BFA9EFBC8CE8AFB7E4B8A4E5A4A9E58187EFBC8CE784B6E5908EE585B6E4B8ADE4B880E5A4A9EFBC8CE4BDA0E4BBACE7BB99E68993E58DA1EFBC8CE8A1A5E4BB8AE5A4A9E79A84E380825BE68AA0E9BCBB5D", false },
    // MesLocalID=852  期望片段: pydxapp.spdb.com.cAppApp.apk
    { "真实数据 MesLocalID=852",
      "28B52FFD210538650100E0707964786170702E737064622E636F6D2E634170704170702E61706B04FCAB737C049135EBE61984EE0201",
      "707964786170702E737064622E636F6D2E634170704170702E61706B", false },
    // MesLocalID=949  期望片段: sxnwqa0h8q0d破涕为笑]
    { "真实数据 MesLocalID=949",
      "28B52FFD21053F350100C873786E777161306838713064E7A0B4E6B695E4B8BAE7AC915D03FCD1919E28FAE9F566B102",
      "73786E777161306838713064E7A0B4E6B695E4B8BAE7AC915D", false },
    // MesLocalID=1431  期望片段: sxnwqa0h8q0d破涕为笑]愉快]
    { "真实数据 MesLocalID=1431",
      "28B52FFD210547750100040273786E777161306838713064E7A0B4E6B695E4B8BAE7AC915DE68489E5BFAB5D03FC51484F14F1E9C566B102",
      "73786E777161306838713064E7A0B4E6B695E4B8BAE7AC915DE68489E5BFAB5D", false },
};

int main()
{
    std::cout << "extractZstdLiteralFragments 真实数据用例：" << std::endl;
    for (size_t i = 0; i < sizeof(kRealCases) / sizeof(kRealCases[0]); ++i)
    {
        check(kRealCases[i].name, kRealCases[i].frameHex,
              kRealCases[i].expectFragHex, kRealCases[i].expectUnrecoverable);
    }

    std::cout << "extractZstdLiteralFragments 体检报告（字面量类型 / 复制指令数）用例：" << std::endl;

    // 用户自己发的 URL 消息（MesLocalID=852）：字面量是 Raw，带 4 条复制指令。
    // 4 条指令说明这条消息的字面量被切成了若干段 —— 所以正文会被粘成
    // "pydxapp.spdb.com.cAppApp.apk" 这种样子，不能当整句读。
    checkInfo("真实 852 URL 消息（Raw 字面量 + 4 条复制指令）",
              "28B52FFD210538650100E0707964786170702E737064622E636F6D2E634170704170702E61706B"
              "04FCAB737C049135EBE61984EE0201",
              1, 0, 0, 0, 4);

    // 用户自己发的证书指纹消息（MesLocalID=853）：整个字面量是 Treeless 霍夫曼，码表在字典里。
    // 一个字面量都取不出来，属于"没有字典就彻底没戏"的那一类。
    checkInfo("真实 853 证书指纹（字典霍夫曼，0 条复制指令）",
              "28B52FFD210581A5030013081C15B6C3D476A8B21D306D87D83B5CD50E59B643AD3BC8B8C3C71D1CDBE1F21D30DEE1B31D9CEE70D51D5CDB615A3BD0DE418B3B546B075A77C0E60E98EF20AD1D30B9C3AC3B546C07FF1D32BA432577A8534666871E9CD28ECECE4783530267BE9EAD2B81A59E9DAF9B79C939543E1C1100",
              0, 0, 0, 1, 0);

    // 之前那条"抠鼻"消息（MesLocalID=692）：Raw 字面量 + 3 条复制指令，
    // 正好对应"原文 45 字节 = 21 字节前缀 + 3 个 8 字节表情"里的那 3 次复制。
    checkInfo("真实 692 抠鼻消息（Raw 字面量 + 3 条复制指令）",
              "28B52FFD21052D0501009873786E777161306838713064E68AA0E9BCBB5D03FC1B464FD4EEB4F04A4101",
              1, 0, 0, 0, 3);

    // 构造：压缩块 + Raw 字面量 4 字节 + 序列段首字节 0x03（= 3 条复制指令）
    //   帧头 = 魔数 + 0x20(单段、无字典、原始大小 1 字节) + 0x10
    //   块头 = (7 << 3) | (2 << 1) | 1 = 0x3D，字面量头 = (4 << 3) | 0 = 0x20
    checkInfo("构造 3 条复制指令",
              "28B52FFD20" "10" "3D0000" "20" "41424344" "03FF",
              1, 0, 0, 0, 3);

    // 构造：块类型 0（Raw_Block，不是压缩块）—— 里的字节直接就是输出，没有"复制指令"可言
    checkInfo("构造 Raw_Block 没有复制指令一说",
              "28B52FFD20" "14" "A10000" "6162636465666768696A6B6C6D6E6F7071727374",
              0, 0, 0, 0, 0);

    // 构造：RLE_Block（块类型 1，块里只存 1 字节、输出重复 10 次）。
    // 注意这是"块"的类型，不是"字面量"的类型 —— 这种块里的字节直接就是输出，没有复制指令，
    // 也不会被算成 RLE 字面量，别混起来。
    checkInfo("构造 RLE_Block 不计入字面量类型",
              "28B52FFD20" "0A" "530000" "7A",
              0, 0, 0, 0, 0);

    // 构造：压缩块里的 RLE 字面量（字面量类型 1）—— 这种才算 rleBlockCount
    //   字面量头 = (8 << 3) | 1 = 0x41，块头 = (2 << 3) | (2 << 1) | 1 = 0x15
    checkInfo("构造 RLE 字面量计入 rleBlockCount",
              "28B52FFD20" "08" "150000" "412E",
              0, 1, 0, 0, 0);

    // 构造：块内霍夫曼（类型 2）—— 码表在块里，属于"理论上能解"的那一类，必须和类型 3 分开记
    checkInfo("构造块内霍夫曼单独归类",
              "28B52FFD20" "09" "250000" "82010203",
              0, 0, 1, 0, 0);

    std::cout << "extractZstdLiteralFragments 构造用例：" << std::endl;

    // ---- 帧头布局：魔数(4) + Descriptor(1) + [Window_Descriptor] + [字典编号] + [原始大小] ----
    // 下面统一用 0x20 当 Descriptor：Single_Segment=1、不带字典、原始大小占 1 字节。
    // 原始大小那一字节只是记录，抠片段时不看它，所以随便写个合理值即可。
    // 块头统一是 3 字节小端：值 = (块大小 << 3) | (块类型 << 1) | 是不是最后一块。

    // Raw_Block（块类型 0）：块里的字节本身就是解压结果的一部分，原样当作明文片段
    //   块头 = (20 << 3) | (0 << 1) | 1 = 0x0000A1
    check("构造 Raw_Block 原样输出",
          "28B52FFD20" "14" "A10000" "6162636465666768696A6B6C6D6E6F7071727374",
          "6162636465666768696A6B6C6D6E6F7071727374", false);

    // RLE_Block（块类型 1）：块里只存 1 个字节，解压时重复 10 次
    //   块头 = (10 << 3) | (1 << 1) | 1 = 0x000053
    check("构造 RLE_Block 展开重复字节",
          "28B52FFD20" "0A" "530000" "7A",
          "7A7A7A7A7A7A7A7A7A7A", false);

    // 压缩块 + Raw 字面量，字面量头占 2 字节（Size_Format=01）：
    //   头 16 位小端值 = (5 << 4) | (1 << 2) | 0 = 0x0054 → 长度 5、类型 Raw
    //   块头 = (7 << 3) | (2 << 1) | 1 = 0x00003D
    check("构造 2 字节字面量头 + Raw 字面量",
          "28B52FFD20" "05" "3D0000" "5400" "68656C6C6F",
          "68656C6C6F", false);

    // 压缩块 + Raw 字面量，字面量头占 3 字节（Size_Format=11）：
    //   头 24 位小端值 = (6 << 4) | (3 << 2) | 0 = 0x00006C → 长度 6、类型 Raw
    //   块头 = (9 << 3) | (2 << 1) | 1 = 0x00004D
    check("构造 3 字节字面量头 + Raw 字面量",
          "28B52FFD20" "06" "4D0000" "6C0000" "776F726C6421",
          "776F726C6421", false);

    // 压缩块 + RLE 字面量（类型 1）：块里只存 1 个字节 '.'，解压时重复 8 次
    //   字面量头 = (8 << 3) | 1 = 0x41（1 字节头形式）
    //   块头 = (2 << 3) | (2 << 1) | 1 = 0x000015
    check("构造 RLE 字面量",
          "28B52FFD20" "08" "150000" "412E",
          "2E2E2E2E2E2E2E2E", false);

    // 压缩块 + Treeless 霍夫曼字面量（类型 3）：码表存在字典里，缺字典就抠不出明文
    //   字面量头 = (16 << 3) | 3 = 0x83
    check("构造 Treeless 字面量（码表在字典里，抠不出）",
          "28B52FFD20" "09" "250000" "83010203",
          NULL, true);

    // 压缩块 + 块内霍夫曼字面量（类型 2）：码表虽然在块里，但要自己实现霍夫曼解码，同样不抠
    //   字面量头 = (16 << 3) | 2 = 0x82
    check("构造块内霍夫曼字面量（不实现解码，抠不出）",
          "28B52FFD20" "09" "250000" "82010203",
          NULL, true);

    // 多块：第一块 Raw 能抠出来，第二块 Treeless 抠不出来 —— 结果应该是"抠到一部分 + 标记有不可还原字面量"
    check("构造 多块混合（Raw + Treeless）",
          "28B52FFD20" "08"
          "200000" "41424344"            // 第 1 块：Raw，4 字节 "ABCD"，不是最后一块
          "250000" "83010203",           // 第 2 块：压缩块 + Treeless，是最后一块
          "41424344", true);

    // 保留块类型（3）：正常数据不该出现，遇到就停，但前面块抠到的片段照常返回
    check("构造 保留块类型，遇到即停",
          "28B52FFD20" "08"
          "200000" "41424344"            // 第 1 块：Raw "ABCD"
          "260000" "01020304",           // 第 2 块：块类型 3（保留值）
          "41424344", false);

    // 帧带 Window_Descriptor（Descriptor 的 Single_Segment_flag = 0 时才有这一字节）：
    //   这里 Descriptor = 0x40 → Single_Segment=0、原始大小占 2 字节，所以块要从第 8 字节开始。
    //   漏跳 Window_Descriptor 会让块位置整体偏 1 字节，什么都抠不出来，是一条容易漏的边界。
    check("构造 带 Window_Descriptor 的帧",
          "28B52FFD40" "00" "1400" "A10000" "6162636465666768696A6B6C6D6E6F7071727374",
          "6162636465666768696A6B6C6D6E6F7071727374", false);

    // 带字典编号的帧（Descriptor = 0x21：Single_Segment=1、字典编号占 1 字节）
    //   真实微信消息就是这种形状，字典编号跳过之后块头才能对得上
    check("构造 带字典编号的帧",
          "28B52FFD21" "05" "14" "A10000" "6162636465666768696A6B6C6D6E6F7071727374",
          "6162636465666768696A6B6C6D6E6F7071727374", false);

    // 最后一个块声明的长度超过实际剩余字节（帧被截断）：能抠多少算多少，不越界读
    check("构造 帧被截断（块长度超出剩余数据）",
          "28B52FFD20" "08"
          "200000" "41424344"            // 第 1 块：Raw "ABCD"
          "250000" "8301",               // 第 2 块：声明 4 字节但只剩 2 字节
          "41424344", false);

    // 第一个块就被截断：一个字节都抠不出来
    check("构造 首块即被截断",
          "28B52FFD20" "14" "A10000" "616263",
          NULL, false);

    // 不是 zstd 帧（魔数不对，这里是 zip 的头）：不硬猜，直接说抠不出来
    check("构造 非 zstd 数据",
          "504B030414000000",
          NULL, false);

    // 数据太短，连帧头都放不下
    check("构造 数据过短",
          "28B52FFD21",
          NULL, false);

    std::cout << "looksLikePlainFragment 用例：" << std::endl;

    // 纯 ASCII
    checkLooksPlain("纯 ASCII 文本", "wxid_abc:\nhello", true);
    // UTF-8 中文（每个字节都 >= 0x80，算正常字符）
    checkLooksPlain("UTF-8 中文", "抠鼻]", true);
    // 空串：没有内容可展示，判 false
    checkLooksPlain("空串", "", false);
    // 10 个字节全是控制字符：占比 100%，判 false
    checkLooksPlain("全是控制字符", std::string("\x01\x02\x03\x04\x05\x06\x07\x08\x0B\x0C", 10), false);
    // 9 个控制字符 + 1 个可见字符：占比 90%，刚好超过阈值，判 false
    checkLooksPlain("控制字符占 90%", std::string("\x01\x02\x03\x04\x05\x06\x07\x08\x0B", 9) + "a", false);
    // 1 个控制字符 + 9 个可见字符：占比 10%，刚好在阈值内，判 true
    checkLooksPlain("控制字符占 10%", std::string("\x01", 1) + "abcdefghi", true);
    // 换行/制表符属于正常字符，不算控制字符
    checkLooksPlain("换行与制表符不算控制字符", "a\tb\nc", true);

    if (0 == g_failed)
    {
        std::cout << "全部通过。" << std::endl;
        return 0;
    }

    std::cout << g_failed << " 个用例失败。" << std::endl;
    return 1;
}
