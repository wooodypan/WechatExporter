//
//  TestCompressedTextRecovery.cpp
//  WechatExporter
//
//  独立小测试：验证 WechatCompressedText.h 里的三个函数 ——
//    stripCompressedFragmentMarker / takeLeadingSenderCandidate / repairTruncatedSenderId
//
//  背景（也就是这个测试要守住的那个线上问题）：
//  消息体被微信用 zstd + 字典压过、本机又没有那份字典时，我们只能从压缩帧里抠出
//  "不依赖字典"的明文片段，内容形如（前缀就是 WECHAT_COMPRESSED_FRAGMENT_MARKER 的值）：
//      [内容不完整] sxnwqa0h8q0d22:\n两个人。
//  这里有三个坑，缺一个就会导出成"群成员 + 默认头像 + 一坨标记文案"：
//    1. 标记自己带空格和冒号，不去掉的话群聊发送者前缀提取会直接把整段标记当成发送者否掉；
//    2. 残片里的发送者 ID 常被字典啃掉一截（少了开头的 "wxid_"），直接拿去查群成员表会落空；
//    3. 少数残片连 ":\n" 都被字典吃掉了，前缀提取根本无从下手，只能靠"开头像 ID 的那串字符"。
//  另外还有一个更隐蔽的坑：knownIds 里同一个人会出现两次（群成员表 + 通讯录），
//  第 2 条的"补 ID"逻辑必须容忍这种重复，不能把它当成"撞上两个不同的成员"（见第 248 行附近的用例）。
//
//  编译运行（需要 Homebrew 的 jsoncpp / libplist 头文件，因为要 include MessageParser.h
//  调用真实的 splitChatroomSender，而不是在测试里重写一遍）：
//    c++ -std=c++11 -IWechatExporter/core -I/opt/homebrew/include \
//        -o /tmp/test_compressed_text WechatExporter/TestCompressedTextRecovery.cpp && /tmp/test_compressed_text
//
//  注意：本文件没有加入 Xcode 工程，只作为开发期自测用。
//

#include "WechatCompressedText.h"
// 端到端那部分要跑真实的"群聊发送者前缀提取"，而不是自己再造一份
#include "MessageParser.h"

#include <iostream>
#include <string>
#include <vector>

static int g_failed = 0;

// 这个群真实存在的那几个成员 ID（取自测试库），用来验证"补回被截断的发送者"。
static const char* kMember1 = "wxid_sxnwqa0h8q0d22";     // 庞晓雯
static const char* kMember2 = "wxid_4411314112412";      // 另一个成员
static const char* kMember3 = "wxid_nc57rjpqebxh22";

static std::vector<std::string> knownIds()
{
    std::vector<std::string> ids;
    ids.push_back(kMember1);
    ids.push_back(kMember2);
    ids.push_back(kMember3);
    return ids;
}

static std::string quoted(const std::string& text)
{
    return "[" + text + "]";
}

// ---- stripCompressedFragmentMarker ----
static void checkStrip(const std::string& name, const std::string& input,
                       bool expectMarked, const std::string& expectRest)
{
    std::string text = input;
    const bool marked = stripCompressedFragmentMarker(text);
    if (marked == expectMarked && text == expectRest)
    {
        std::cout << "  [PASS] " << name << std::endl;
        return;
    }

    ++g_failed;
    std::cout << "  [FAIL] " << name << std::endl;
    std::cout << "         剥到标记=" << (marked ? "true" : "false")
              << " 期望=" << (expectMarked ? "true" : "false") << std::endl;
    std::cout << "         剩余=" << quoted(text) << " 期望=" << quoted(expectRest) << std::endl;
}

// ---- takeLeadingSenderCandidate ----
static void checkTake(const std::string& name, const std::string& input,
                      const std::string& expectCandidate, const std::string& expectRest)
{
    std::string rest;
    const std::string candidate = takeLeadingSenderCandidate(input, rest);
    if (candidate == expectCandidate && rest == expectRest)
    {
        std::cout << "  [PASS] " << name << std::endl;
        return;
    }

    ++g_failed;
    std::cout << "  [FAIL] " << name << std::endl;
    std::cout << "         候选=" << quoted(candidate) << " 期望=" << quoted(expectCandidate) << std::endl;
    std::cout << "         剩余=" << quoted(rest) << " 期望=" << quoted(expectRest) << std::endl;
}

// ---- repairTruncatedSenderId ----
static void checkRepair(const std::string& name, const std::string& fragment,
                        const std::vector<std::string>& ids, const std::string& expect)
{
    const std::string got = repairTruncatedSenderId(fragment, ids);
    if (got == expect)
    {
        std::cout << "  [PASS] " << name << std::endl;
        return;
    }

    ++g_failed;
    std::cout << "  [FAIL] " << name << std::endl;
    std::cout << "         结果=" << quoted(got) << " 期望=" << quoted(expect) << std::endl;
}

// ---- sanitizeUtf8 ----
static void checkSanitize(const std::string& name, const std::string& input, const std::string& expect)
{
    const std::string got = sanitizeUtf8(input);
    if (got == expect)
    {
        std::cout << "  [PASS] " << name << std::endl;
        return;
    }

    ++g_failed;
    std::cout << "  [FAIL] " << name << std::endl;
    std::cout << "         结果（字节）=";
    for (size_t i = 0; i < got.size(); ++i)
    {
        std::printf("%02X ", static_cast<unsigned char>(got[i]));
    }
    std::cout << std::endl << "         期望（字节）=";
    for (size_t i = 0; i < expect.size(); ++i)
    {
        std::printf("%02X ", static_cast<unsigned char>(expect[i]));
    }
    std::cout << std::endl;
}

// 把 MessageParser::parse 里对 content 做的那套处理原样跑一遍，做端到端校验：
//   剥标记 → splitChatroomSender 提前缀 → 补被截断的 ID → 正文挂回标记
// 返回真 = 认出了发送者。outSenderId / outText 是"最终会被写进 JSON 的发送者 + 正文"。
static bool recoverSender(const std::string& content, const std::vector<std::string>& ids,
                          std::string& outSenderId, std::string& outText)
{
    std::string text = content;
    std::string senderId;
    outSenderId.clear();

    const bool compressedPlaceholder = stripCompressedFragmentMarker(text);
    if (!compressedPlaceholder)
    {
        outText = text;
        return false;
    }

    // 这里用的就是生产代码里那个函数，不是测试自己重写的版本
    if (!splitChatroomSender(text, senderId))
    {
        // 残片里连 ":\n" 都被字典吃掉了 → 退化成"开头那串像 ID 的字符"
        std::string rest;
        const std::string candidate = takeLeadingSenderCandidate(text, rest);
        senderId = repairTruncatedSenderId(candidate, ids);
        if (!senderId.empty())
        {
            text = rest;
        }
    }
    else
    {
        const std::string repaired = repairTruncatedSenderId(senderId, ids);
        if (!repaired.empty())
        {
            senderId = repaired;
        }
    }

    outSenderId = senderId;
    outText = std::string(WECHAT_COMPRESSED_FRAGMENT_MARKER) + text;
    return !senderId.empty();
}

static void checkRecover(const std::string& name, const std::string& content,
                         const std::vector<std::string>& ids,
                         const std::string& expectSender, const std::string& expectText)
{
    std::string senderId;
    std::string text;
    recoverSender(content, ids, senderId, text);
    if (senderId == expectSender && text == expectText)
    {
        std::cout << "  [PASS] " << name << std::endl;
        return;
    }

    ++g_failed;
    std::cout << "  [FAIL] " << name << std::endl;
    std::cout << "         发送者=" << quoted(senderId) << " 期望=" << quoted(expectSender) << std::endl;
    std::cout << "         正文=" << quoted(text) << " 期望=" << quoted(expectText) << std::endl;
}

int main()
{
    const std::string marker = WECHAT_COMPRESSED_FRAGMENT_MARKER;

    std::cout << "stripCompressedFragmentMarker 用例：" << std::endl;

    // 正常形态：标记 + 残片 → 标记被剥掉
    checkStrip("标记 + 残片", marker + "sxnwqa0h8q0d22:\n两个人。",
               true, "sxnwqa0h8q0d22:\n两个人。");
    // 只有标记、什么残片都没抠出来（极端情况，不能崩）
    checkStrip("只有标记", marker, true, "");
    // 普通明文消息：一个字都不能动，也不能误判成"残片"
    checkStrip("普通明文消息", "wxid_abc:\n你好", false, "wxid_abc:\n你好");
    // 整段"无法还原"占位文案：它连残片都没有，不该走这条补救逻辑
    checkStrip("无法还原占位文案", WECHAT_COMPRESSED_UNAVAILABLE_TEXT,
               false, WECHAT_COMPRESSED_UNAVAILABLE_TEXT);
    // 空串
    checkStrip("空串", "", false, "");
    // 标记前多了个空格就不是我们的标记了，别自作聪明去剥
    checkStrip("标记前多一个空格", " " + marker + "abc", false, " " + marker + "abc");

    std::cout << "takeLeadingSenderCandidate 用例：" << std::endl;

    // 用户报的那种残片：前缀完整，但少了开头的 "wxid_"
    checkTake("残片带 \":\\n\" 前缀", "sxnwqa0h8q0d22:\n两个人。",
              "sxnwqa0h8q0d22", "两个人。");
    // 连换行、冒号都被字典吃掉的残片：只能靠开头这串 ID 字符
    checkTake("残片连冒号都没有", "sxnwqa0h8q0d抠鼻]",
              "sxnwqa0h8q0d", "抠鼻]");
    // 只有冒号、没有换行（少见的脏数据形态也要容忍）
    checkTake("只有冒号没换行", "sxnwqa0h8q0d22:两个人。",
              "sxnwqa0h8q0d22", "两个人。");
    // Windows 换行
    checkTake("Windows 换行", "wxid_abc:\r\n正文",
              "wxid_abc", "正文");
    // 正文以中文开头（发送者前缀整段被字典吃掉）：取不到候选，一个字符都不能吐出去
    checkTake("正文以中文开头", "两个人。",
              "", "两个人。");
    // 以冒号开头（比如截断得只剩冒号）
    checkTake("开头就是冒号", ":\n两个人。",
              "", ":\n两个人。");
    // 只有 ID、后面什么都没有
    checkTake("只有 ID", "sxnwqa0h8q0d22",
              "sxnwqa0h8q0d22", "");
    // 群里 openim 风格的 ID 带 @
    checkTake("openim 风格的 ID", "@openim_abc:\n正文", "@openim_abc", "正文");

    std::cout << "repairTruncatedSenderId 用例：" << std::endl;

    // 残片本身就是完整 ID
    checkRepair("本身已是完整 ID", kMember2, knownIds(), kMember2);
    // 少了 "wxid_" 前缀 —— 这就是线上最常见的那种
    checkRepair("补 wxid_ 前缀", "sxnwqa0h8q0d22", knownIds(), kMember1);
    // 被啃得只剩中间一段：走"唯一子串"匹配
    checkRepair("唯一子串匹配", "sxnwqa0h8q0d", knownIds(), kMember1);
    checkRepair("唯一子串匹配（数字段）", "11314112", knownIds(), kMember2);
    // 太短的残片不许走子串匹配，免得认错人
    checkRepair("残片太短不猜", "xn", knownIds(), "");
    // 谁也对不上：返回空串，调用方按"发送者未知"处理
    checkRepair("对不上任何成员", "wxid_notexist", knownIds(), "");
    // 空串
    checkRepair("空残片", "", knownIds(), "");
    // 空成员表（极端情况：成员表没加载出来）
    {
        std::vector<std::string> emptyIds;
        checkRepair("成员表为空", "sxnwqa0h8q0d22", emptyIds, "");
    }
    // 子串能撞上多个成员时宁可不猜
    {
        std::vector<std::string> ambiguous;
        ambiguous.push_back("wxid_aaaabbbb1111");
        ambiguous.push_back("wxid_aaaabbbb2222");
        checkRepair("子串撞上多个成员不猜", "aaaabbbb", ambiguous, "");
    }
    // 线上故障回归：同一个人被列了两次（群成员表 + 通讯录），必须还是认出他来。
    // 早先的写法按"命中次数 > 1"判歧义，结果群里凡是好友发的消息、残片又被啃掉一截，
    // 统统认不出发送者 —— 导出成"群成员 + 默认头像"。
    {
        std::vector<std::string> duplicated = knownIds();
        duplicated.push_back(kMember1);     // 与成员表里的第一条是同一个人
        checkRepair("同一人出现两次（群成员+通讯录）", "sxnwqa0h8q0d", duplicated, kMember1);
        checkRepair("同一人出现两次（补 wxid_ 前缀）", "sxnwqa0h8q0d22", duplicated, kMember1);
    }
    // 残片比真 ID 还长：ID 后面直接粘了别的碎字符（拼接出来的残片）
    checkRepair("残片粘了多余字符", "wxid_sxnwqa0h8q0d22abc", knownIds(), kMember1);
    // 残片比真 ID 长、且有两个 ID 都能当它的开头 → 不猜
    {
        std::vector<std::string> prefixAmbiguous;
        prefixAmbiguous.push_back("wxid_aaaa");
        prefixAmbiguous.push_back("wxid_aaaabb");
        checkRepair("残片过长且开头有歧义不猜", "wxid_aaaabbbb", prefixAmbiguous, "");
    }

    std::cout << "sanitizeUtf8 用例：" << std::endl;

    // 合法内容一个字都不能动
    checkSanitize("合法 ASCII", "wxid_abc", "wxid_abc");
    checkSanitize("合法中文", "两个人。", "两个人。");
    checkSanitize("合法 emoji", "😆", "😆");
    checkSanitize("空串", "", "");
    checkSanitize("换行与制表符", "a\tb\nc", "a\tb\nc");

    // 被切断的中文：一个 3 字节汉字只剩前 2 字节（残片里最常见的坏法）
    checkSanitize("中文被切掉尾巴",
                  std::string("ab") + "\xE6\x8A",
                  std::string("ab") + "\xEF\xBF\xBD");
    // 只剩第 1 字节
    checkSanitize("中文只剩首字节",
                  std::string("ab") + "\xE6",
                  std::string("ab") + "\xEF\xBF\xBD");
    // 续字节跑到开头：截断得只剩后两字节
    checkSanitize("只剩下续字节",
                  std::string("ab") + "\x8A\xA0",
                  std::string("ab") + "\xEF\xBF\xBD");
    // 一串连续坏字节只留一个替换字符，别堆满问号
    checkSanitize("连续坏字节只留一个",
                  std::string("a") + "\x8A\xA0\xBC\xBD" + "b",
                  std::string("a") + "\xEF\xBF\xBD" + "b");
    // 坏字节夹在两个好字中间
    checkSanitize("坏字节夹在中间",
                  std::string("两") + "\xE4\xB8" + std::string("人"),
                  std::string("两") + "\xEF\xBF\xBD" + std::string("人"));
    // 首字节像是 4 字节 emoji 但只给了一半
    checkSanitize("emoji 被切断",
                  std::string("\xF0\x9F\x98"),
                  "\xEF\xBF\xBD");
    // 0xC0 / 0xC1 是"过短编码"，按非法处理
    checkSanitize("过短编码 0xC0",
                  std::string("\xC0\x80"),
                  "\xEF\xBF\xBD");

    std::cout << "端到端（模拟 MessageParser 的处理）：" << std::endl;

    // 用户实际报的那条：MesSvrID=354753264178561998
    checkRecover("线上案例：前缀被啃掉 wxid_ 的残片",
                 marker + "sxnwqa0h8q0d22:\n两个人。", knownIds(),
                 kMember1,
                 marker + "两个人。");

    // 同一批数据里的另一条：连冒号换行都被啃掉了，只认得出发送者
    checkRecover("前缀连冒号都被啃掉的残片",
                 marker + "sxnwqa0h8q0d抠鼻]", knownIds(),
                 kMember1,
                 marker + "抠鼻]");

    // 用户实际报的那条（MesSvrID=4425678268269394625，自己的好友在群里发的 [抠鼻][抠鼻][抠鼻]）：
    // 关键差别是**成员列表里有重复项**（同一个人既在群成员表、又在通讯录），
    // 必须照样认得出人，否则导出就是"群成员 + 默认头像"。
    {
        std::vector<std::string> duplicated = knownIds();
        duplicated.push_back(kMember1);
        duplicated.push_back(kMember2);
        checkRecover("线上案例：成员列表有重复项也要认出人",
                     marker + "sxnwqa0h8q0d抠鼻]", duplicated,
                     kMember1,
                     marker + "抠鼻]");
    }

    // 残片里什么都没有：不许瞎认发送者
    checkRecover("认不出发送者的残片",
                 marker + "两个人。", knownIds(),
                 "",
                 marker + "两个人。");

    if (0 == g_failed)
    {
        std::cout << "全部通过。" << std::endl;
        return 0;
    }

    std::cout << g_failed << " 个用例失败。" << std::endl;
    return 1;
}
