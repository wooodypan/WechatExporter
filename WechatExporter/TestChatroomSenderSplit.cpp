//
//  TestChatroomSenderSplit.cpp
//  WechatExporter
//
//  独立小测试：验证 splitChatroomSender（定义在 core/MessageParser.h）在群聊消息 content
//  各种输入下的行为是否正确。改动群聊发送者解析逻辑后，跑一遍这个再提交会安心很多。
//
//  编译运行（macOS，依赖 Homebrew 的 jsoncpp / libplist 头文件）：
//    c++ -std=c++11 -IWechatExporter/core -I/opt/homebrew/include \
//        -o /tmp/test_sender WechatExporter/TestChatroomSenderSplit.cpp && /tmp/test_sender
//
//  注意：本文件没有加入 Xcode 工程，只作为开发期自测用。
//

#include "MessageParser.h"
#include "WechatCompressedText.h"

#include <iostream>
#include <string>

static int g_failed = 0;

// 一条用例：input 是数据库里读出来的原始 content，expectSender 是期望抠出来的发送者
//（空字符串表示"应该抠不出来"），expectBody 是抠完之后剩下的正文。
static void check(const std::string& name, const std::string& input,
                  const std::string& expectSender, const std::string& expectBody)
{
    std::string content = input;
    std::string sender;
    const bool ok = splitChatroomSender(content, sender);

    const bool expectOk = !expectSender.empty();
    const bool senderMatch = (sender == expectSender);
    const bool bodyMatch = (content == (expectOk ? expectBody : input));

    if (ok == expectOk && senderMatch && bodyMatch)
    {
        std::cout << "  [PASS] " << name << std::endl;
        return;
    }

    ++g_failed;
    std::cout << "  [FAIL] " << name << std::endl;
    std::cout << "         返回=" << (ok ? "true" : "false")
              << " 期望返回=" << (expectOk ? "true" : "false") << std::endl;
    std::cout << "         发送者=[" << sender << "] 期望=[" << expectSender << "]" << std::endl;
    std::cout << "         剩余正文=[" << content << "] 期望=[" << (expectOk ? expectBody : input) << "]" << std::endl;
}

int main()
{
    std::cout << "splitChatroomSender 用例：" << std::endl;

    // 1. 标准形态：wxid 前缀 + \n + 正文（群里最常见的文字消息）
    check("标准 wxid 前缀",
          "wxid_sxnwqa0h8q0d22:\n好，我等晚上研究研究",
          "wxid_sxnwqa0h8q0d22", "好，我等晚上研究研究");

    // 2. 群成员 ID 也可能是 xxx@chatroom 或微信新版的 openim 前缀
    check("chatroom 风格前缀",
          "12345678@chatroom:\n<msg><img aeskey=\"abc\"/></msg>",
          "12345678@chatroom", "<msg><img aeskey=\"abc\"/></msg>");

    // 3. 少数数据是 Windows 换行 \r\n
    check("\\r\\n 换行",
          "wxid_abc:\r\nhello world",
          "wxid_abc", "hello world");

    // 4. 前缀后就是空正文（消息体为空）也不能崩
    check("空正文",
          "wxid_abc:\n",
          "wxid_abc", "");

    // 5. 普通单聊/系统消息：没有前缀，原样不动
    check("无前缀的纯文本",
          "课后考试成绩达到60分\n学习时长达到2分钟",
          "", "");

    // 6. 正文里本来就带换行，不能误判
    check("正文自带换行",
          "第一行内容\n第二行内容",
          "", "");

    // 7. 正文里有 "冒号+空格" 但不是前缀
    check("冒号后跟空格",
          "注意: 这个不是前缀\n下一行",
          "", "");

    // 8. 正文里有 URL，冒号后面跟了换行 —— 靠"前缀不许含冒号/空格"挡住
    check("URL 误判防护",
          "看看 http://example.com/a:\n这类链接",
          "", "");

    // 9. 缺字典的占位文案：没有换行，必须原样返回
    check("缺字典占位文案",
          WECHAT_COMPRESSED_UNAVAILABLE_TEXT,
          "", "");

    // 12. 带上"片段"标记的原文：标记自己带空格和冒号，必须判失败 ——
    //     所以 MessageParser 在调用 splitChatroomSender 之前一定要先把标记剥掉
    //     （见 TestCompressedTextRecovery.cpp 里的 stripCompressedFragmentMarker 用例）。
    check("带片段标记的原文（未剥标记时必须判失败）",
          std::string(WECHAT_COMPRESSED_FRAGMENT_MARKER) + "sxnwqa0h8q0d22:\n两个人。",
          "", "");

    // 13. 剥掉标记之后，前缀提取就正常了（发送者 ID 少了 "wxid_"，由调用方再补回来）
    check("剥掉标记后的残片",
          "sxnwqa0h8q0d22:\n两个人。",
          "sxnwqa0h8q0d22", "两个人。");

    // 10. 前缀过长（超过 64 字符）当异常数据，不认
    check("超长前缀",
          std::string(70, 'x') + ":\n正文",
          "", "");

    // 11. 前缀里带空格，不是合法 wxid
    check("前缀含空格",
          "some name:\n正文",
          "", "");

    // 14. 单字符前缀（脏数据里可能出现的极短 ID）仍然认，但要求非空
    check("单字符前缀",
          "a:\n正文",
          "a", "正文");

    if (g_failed == 0)
    {
        std::cout << "全部通过。" << std::endl;
        return 0;
    }

    std::cout << g_failed << " 个用例失败。" << std::endl;
    return 1;
}
