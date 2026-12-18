//
//  WechatCompressedText.h
//  WechatExporter
//
//  专门管一件事：**消息体被 zstd + 微信字典压过、本机又没有那份字典时，这条消息在 text 里长什么样**，
//  以及怎么从这种"残片"里尽量把发送者认出来。
//
//  为什么要有这个文件：
//  这种消息解不开时，我们只能从压缩帧里抠出"不依赖字典"的明文片段（见 ZstdLiteralRecovery.h），
//  抠出来的东西是**残缺**的，典型形态是 "sxnwqa0h8q0d22:\n两个人。" —— 注意它少了开头的 "wxid_"，
//  因为 "wxid_" 这种常见片段存在字典里、不会出现在字面量里。于是：
//    1. 不能静默把它当正文输出（用户会以为原文就是这样）→ 所以给固定的标记前缀；
//    2. 这个标记前缀会让"群聊发送者前缀"提取失效（标记里带空格和冒号，会被判成非法发送者）
//       → 所以解析前必须先把它剥掉；
//    3. 剥掉之后发送者 ID 仍然可能少一截 → 拿群成员列表把它补回来，这样昵称/头像还能对上。
//
//  这个头文件刻意不依赖项目里任何其它头文件，也不依赖 libzstd，
//  测试程序可以直接 include 它（见 WechatExporter/TestCompressedTextRecovery.cpp）。
//

#ifndef WechatExporter_WechatCompressedText_h
#define WechatExporter_WechatCompressedText_h

#include <cstddef>
#include <string>
#include <vector>

// ==================== 两种兜底文案 ====================
// 注意：这两个字符串是"约定"，写的地方（WechatParser.cpp）和读的地方（MessageParser.cpp）
// 都用这里的宏，避免两边各写一份、改一边忘了另一边。

// 至少抠出了明文片段：text = 这个标记 + 片段。
// 片段本身可能只是一句话的头尾，所以标记必须留着，让人一眼看出"这不是完整原文"。
// 注意：标记里**不能有换行**，否则会干扰群聊发送者前缀的提取；也不要以 "[" 之外的东西开头，
// 保持"一眼能看出是我们加的"这种观感。
#define WECHAT_COMPRESSED_FRAGMENT_MARKER "[内容不完整] "

// 连片段都抠不出来（字面量被霍夫曼编码、码表存在字典里）：text 就是这个占位文案。
#define WECHAT_COMPRESSED_UNAVAILABLE_TEXT "[内容无法还原]"

// 把"片段"标记前缀剥掉。返回 true 表示 content 原本挂着这个标记（也就是说：这段文字是
// **残缺**的残片，不一定是这条消息的完整原文），同时标记已经被删掉。
// 整段"[内容无法还原]"（WECHAT_COMPRESSED_UNAVAILABLE_TEXT）占位文案不走这里 ——
// 它连残片都没有，没什么可解析的。
inline bool stripCompressedFragmentMarker(std::string& text)
{
    const std::string marker = WECHAT_COMPRESSED_FRAGMENT_MARKER;
    if (text.size() >= marker.size() && 0 == text.compare(0, marker.size(), marker))
    {
        text.erase(0, marker.size());
        return true;
    }
    return false;
}

// 这个字符算不算"微信 ID 里会出现的字符"。
// 微信 ID 是字母数字下划线；"-" 和 "@" 留给 "@chatroom"、"gh_xxx" 这种特例。
inline bool isSenderIdChar(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '@';
}

// 判断 text[pos] 是不是一个"合法 UTF-8 字符"的开头，是的话用 charSize 告诉调用方它占几个字节。
// 只做最基本的合法性检查（首字节形态 + 后续必须是 10xxxxxx），够用了。
inline bool utf8CharSize(const std::string& text, size_t pos, size_t& charSize)
{
    charSize = 0;
    if (pos >= text.size())
    {
        return false;
    }

    const unsigned char c = static_cast<unsigned char>(text[pos]);
    if (c < 0x80)
    {
        charSize = 1;
        return true;
    }
    if ((c & 0xE0) == 0xC0)
    {
        charSize = 2;
    }
    else if ((c & 0xF0) == 0xE0)
    {
        charSize = 3;
    }
    else if ((c & 0xF8) == 0xF0)
    {
        charSize = 4;
    }
    else
    {
        return false;   // 0x80~0xBF（续字节）或 0xF8 以上都不是合法开头
    }

    if (c == 0xC0 || c == 0xC1)
    {
        return false;   // 这两种开头是"过短编码"，按非法处理
    }
    if (pos + charSize > text.size())
    {
        return false;   // 被截断了：这个字符缺尾巴
    }
    for (size_t k = 1; k < charSize; ++k)
    {
        if ((static_cast<unsigned char>(text[pos + k]) & 0xC0) != 0x80)
        {
            return false;
        }
    }
    return true;
}

// 把不合法的 UTF-8 字节换成 U+FFFD（�）。
//
// 为什么必须做：压缩帧里的"明文片段"是从字典匹配的**缝隙**里抠出来的，一个中文字在 UTF-8 里
// 占 3 字节，很容易"前两字节落在字面量里、第三字节落在字典匹配里"，抠到手上就成了半个字符。
// 实测 4043 条残片里有 1471 条（36%）含这种坏字节。JSON 必须是合法 UTF-8，
// 这些字节原样写进去就是坏文件（或者前端显示成一堆乱码方块），所以统一换掉。
//
// 连续的坏字节只留一个 �：它们通常是同一个被切断的字符，堆一串问号既难看也没信息量。
inline std::string sanitizeUtf8(const std::string& text)
{
    static const char kReplacement[] = "\xEF\xBF\xBD";   // U+FFFD
    std::string out;
    out.reserve(text.size());

    size_t i = 0;
    while (i < text.size())
    {
        size_t charSize = 0;
        if (utf8CharSize(text, i, charSize))
        {
            out.append(text, i, charSize);
            i += charSize;
            continue;
        }

        out.append(kReplacement);
        ++i;
        // 后面跟着的"续字节"（10xxxxxx）属于同一个被切断的字符，一起吃掉
        while (i < text.size() && (static_cast<unsigned char>(text[i]) & 0xC0) == 0x80)
        {
            ++i;
        }
    }

    return out;
}

// 从残片开头取出"像发送者 ID 的一串字符"，同时把它后面紧跟着的分隔符（":"、":" + 换行）
// 一起吃掉。残片里换行和冒号经常也在字典里，所以对"只有冒号没换行"、"连冒号都没有"的形态都容忍 ——
// 反正后面还要拿群成员列表核对，取错了自然会被拒掉。
//
// 返回取到的候选 ID（取不到返回空串）；rest 是候选 ID 之后剩下的部分，调用方用它当正文。
inline std::string takeLeadingSenderCandidate(const std::string& text, std::string& rest)
{
    rest = text;
    if (text.empty())
    {
        return "";
    }

    size_t end = 0;
    while (end < text.size() && isSenderIdChar(text[end]))
    {
        ++end;
    }
    if (0 == end)
    {
        return "";
    }

    size_t consumed = end;
    if (consumed < text.size() && ':' == text[consumed])
    {
        ++consumed;
        if (consumed < text.size() && '\n' == text[consumed])
        {
            ++consumed;
        }
        else if (consumed + 1 < text.size() && '\r' == text[consumed] && '\n' == text[consumed + 1])
        {
            consumed += 2;
        }
    }

    rest = text.substr(consumed);
    return text.substr(0, end);
}

// 拿"已知的成员 ID 列表"把一个可能被截断的发送者 ID 补回完整形态。
// 四种尝试，可靠性从高到低：
//   1. 它本身就是完整 ID（残片运气好，把整串都抠出来了）；
//   2. 给它补上最常见的 "wxid_" 前缀（微信个人号基本都是这个开头）；
//   3. 它是某个已知 ID 的一段 —— 兜住"截掉的不止 wxid_"的情况（实测最常见的就是这种：
//      只剩 "sxnwqa0h8q0d"，真身是 "wxid_sxnwqa0h8q0d22"）；
//   4. 某个已知 ID 是它的开头 —— 兜住反过来的情况：残片比真 ID 还长，
//      因为残片是"若干不相邻片段拼起来的"，ID 后面可能直接粘着别的碎字符（见 ZstdLiteralRecovery.h）。
// 3、4 都要求**唯一命中**：真的是两个不同的人撞上同一个片段就不猜了，宁可按"发送者未知"处理，
// 也不要认错人。
// 都失败返回空串。
//
// 【踩过的坑，别再改回去】knownIds 里同一个人出现两次是**正常现象**，不是异常：
// 群成员表里有一个 "wxid_xxx"，通讯录里往往还有一个同样的 "wxid_xxx"，调用方是把两个来源
// 首尾相接拼成一个 vector 传进来的。所以"命中两次"必须判成"命中的是同一个人"，
// 只能拿 ID 是否**不同**来判断歧义；早先按"命中次数 > 1 就放弃"写，导致群里凡是你好友发的
// 消息、只要残片被啃掉一截，就统统认不出发送者（显示成"群成员"+ 默认头像）。
//
// minSubstringLength：第 3、4 条的准入门槛。太短的残片（比如 "ab"）会跟一堆 ID 撞上，
// 所以短于这个长度就不走包含匹配。
inline std::string repairTruncatedSenderId(const std::string& fragment,
                                           const std::vector<std::string>& knownIds,
                                           size_t minSubstringLength = 6)
{
    if (fragment.empty())
    {
        return "";
    }

    for (size_t i = 0; i < knownIds.size(); ++i)
    {
        if (knownIds[i] == fragment)
        {
            return fragment;
        }
    }

    // 至少 3 个字符才值得补前缀，否则 "wxid_a" 这种基本不可能存在
    if (fragment.size() >= 3)
    {
        const std::string withPrefix = "wxid_" + fragment;
        for (size_t i = 0; i < knownIds.size(); ++i)
        {
            if (knownIds[i] == withPrefix)
            {
                return withPrefix;
            }
        }
    }

    if (fragment.size() >= minSubstringLength)
    {
        std::string uniqueMatch;
        for (size_t i = 0; i < knownIds.size(); ++i)
        {
            if (knownIds[i].find(fragment) == std::string::npos)
            {
                continue;
            }
            if (uniqueMatch.empty())
            {
                uniqueMatch = knownIds[i];
            }
            else if (uniqueMatch != knownIds[i])
            {
                return "";  // 撞上的是两个**不同**的人，不猜
            }
            // 否则：同一个人被列了两次（群成员表 + 通讯录），不算歧义
        }
        if (!uniqueMatch.empty())
        {
            return uniqueMatch;
        }
    }

    // 残片比真 ID 还长：真 ID 必须是残片的开头（残片是从正文开头截的，ID 一定在最前面）。
    // 用"必须从头匹配"而不是"随便包含"，是为了压住误判 —— 否则残片里随便一段字符恰好
    // 出现在某个 ID 中间就会被认成发送者。
    std::string uniqueMatch;
    for (size_t i = 0; i < knownIds.size(); ++i)
    {
        const std::string& id = knownIds[i];
        if (id.size() < minSubstringLength || id.size() >= fragment.size())
        {
            continue;
        }
        if (fragment.compare(0, id.size(), id) != 0)
        {
            continue;
        }
        if (uniqueMatch.empty())
        {
            uniqueMatch = id;
        }
        else if (uniqueMatch != id)
        {
            return "";  // 有两个 ID 都能当这段残片的开头，不猜
        }
    }

    return uniqueMatch;
}

#endif /* WechatExporter_WechatCompressedText_h */
