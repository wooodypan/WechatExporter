//
//  ZstdLiteralRecovery.h
//  WechatExporter
//
//  从"缺字典、解不开"的 zstd 帧里，尽量把明文片段抠出来。
//
//  为什么需要它：
//  微信（WCDB）把一部分消息体用 zstd + 训练字典压缩后存进 Chat_xxx 表，压缩帧头里记着
//  字典编号（实测 iOS 微信 8.0.x 都是 5）。拿不到那份字典时，libzstd 会直接报
//  `Dictionary mismatch`，整条消息就一点都读不出来。但帧里有一部分字节是**不依赖字典**的，
//  可以先捞出来当线索用，总比只显示一句"解压失败"强。
//
//  为什么能捞：
//  一个 zstd 压缩块 = 「字面量段 + 序列段」。其中 Raw/RLE 字面量就是**原样输出**的字节，
//  一定会出现在解压结果里，而且完全不依赖字典。序列段里"从字典复制"的部分补不上，
//  所以捞出来的是**片段**，不是完整正文。
//
//  捞不回来的情况：
//  字面量被霍夫曼编码时（Literals_Block_Type = 2 或 3）拿不到明文。
//  - Treeless(3) 的霍夫曼码表就存在字典里，缺字典等于没了码表；
//  - Compressed(2) 的码表虽然在块里，但要自己实现一遍霍夫曼解码，为了这点收益不值得。
//  实测微信的压缩消息里约 92% 是 Treeless，所以这条路只救得回一小部分消息。
//
//  这个头文件刻意不依赖项目里任何其它头文件，也不依赖 libzstd，
//  这样测试程序可以单独编译它（见 WechatExporter/TestZstdLiteralFragments.cpp）。
//

#ifndef WechatExporter_ZstdLiteralRecovery_h
#define WechatExporter_ZstdLiteralRecovery_h

#include <cstddef>
#include <string>

// ==================== zstd 帧结构里几个"按规范写死"的字段宽度 ====================
// Frame_Header_Descriptor 的低 2 位 = Dictionary_ID 字段占几个字节
static const size_t kZstdDictIdFieldSizes[4] = { 0, 1, 2, 4 };
// Frame_Header_Descriptor 第 5 位(Single_Segment_flag) 为 1 时，Frame_Content_Size 占几个字节
static const size_t kZstdSingleSegmentSizeSizes[4] = { 1, 2, 4, 8 };
// 该位为 0 时（也就是帧里还带 Window_Descriptor），Frame_Content_Size 占几个字节
static const size_t kZstdRegularSizeSizes[4] = { 0, 2, 4, 8 };

// 从一个压缩块的开头读「字面量段」，把能直接当明文用的字节追加到 fragments 里。
// hasUnrecoverableLiterals 用来告诉调用方"这个块的字面量被霍夫曼编码了，抠不出来"。
inline void readZstdLiteralFragments(const unsigned char* block, size_t blockSize,
                                     std::string& fragments, bool& hasUnrecoverableLiterals)
{
    if (blockSize < 1)
    {
        return;
    }

    const unsigned char header = block[0];
    // 低 2 位是字面量类型：0=Raw(原样) 1=RLE(单字节重复) 2=霍夫曼(码表在块里) 3=霍夫曼(码表在字典里)
    const unsigned literalsType = header & 0x03;
    // 第 2~3 位是 Size_Format，它和下面的"头占几个字节"是绑在一起的
    const unsigned sizeFormat = (header >> 2) & 0x03;

    if (literalsType > 1)
    {
        hasUnrecoverableLiterals = true;
        return;
    }

    // 长度字段有三种编码方式，同时决定头占几个字节：
    size_t headerSize = 1;
    size_t regeneratedSize = 0;
    if (0 == sizeFormat || 2 == sizeFormat)
    {
        // 1 字节头：长度占高 5 位（最多 31）
        regeneratedSize = header >> 3;
    }
    else if (1 == sizeFormat)
    {
        // 2 字节头：长度占高 12 位
        if (blockSize < 2)
        {
            return;
        }
        regeneratedSize = (static_cast<size_t>(block[0]) | (static_cast<size_t>(block[1]) << 8)) >> 4;
        headerSize = 2;
    }
    else
    {
        // 3 字节头：长度占高 20 位
        if (blockSize < 3)
        {
            return;
        }
        regeneratedSize = (static_cast<size_t>(block[0]) | (static_cast<size_t>(block[1]) << 8) |
                           (static_cast<size_t>(block[2]) << 16)) >> 4;
        headerSize = 3;
    }

    if (headerSize >= blockSize)
    {
        return;
    }

    if (0 == literalsType)
    {
        // Raw：这 regeneratedSize 个字节就是原样输出的字节，直接当明文片段。
        // 长度字段是压缩数据里读出来的、不可信，所以要拿块的实际大小压一下。
        const size_t available = blockSize - headerSize;
        fragments.append(reinterpret_cast<const char*>(block + headerSize),
                         (regeneratedSize < available) ? regeneratedSize : available);
    }
    else
    {
        // RLE：块里只存 1 个字节，输出时重复 regeneratedSize 次
        fragments.append(regeneratedSize, static_cast<char>(block[headerSize]));
    }
}

// 扫一遍整帧，把所有能取到的明文片段按出现顺序拼起来。
// 返回 true 表示至少取到了一些字节；hasUnrecoverableLiterals 表示"有部分字面量是霍夫曼编码、取不到"。
inline bool extractZstdLiteralFragments(const void* content, size_t size,
                                        std::string& fragments, bool& hasUnrecoverableLiterals)
{
    fragments.clear();
    hasUnrecoverableLiterals = false;

    // 正常微信消息的明文片段不可能这么大，纯粹是防御：别被畸形数据带着一直往后读
    const size_t kMaxFragmentBytes = 1 << 20;

    if (NULL == content || size < 6)
    {
        return false;
    }

    const unsigned char* data = static_cast<const unsigned char*>(content);
    if (data[0] != 0x28 || data[1] != 0xB5 || data[2] != 0x2F || data[3] != 0xFD)
    {
        return false;   // 不是标准 zstd 帧（魔数不对），不硬猜
    }

    // ---- 先跳过帧头，算出一整帧的第一个块从哪儿开始 ----
    // 帧头的字段顺序是：魔数(4) + Frame_Header_Descriptor(1) + [Window_Descriptor] + [Dictionary_ID] + [Frame_Content_Size]
    // 方括号里的字段都是"按需存在"的，靠 Descriptor 的各个标志位决定要不要跳。
    const unsigned char descriptor = data[4];
    const bool singleSegment = (0 != ((descriptor >> 5) & 0x01));
    // 只有 Single_Segment_flag = 0 时才有这个 1 字节的 Window_Descriptor，漏跳会把块位置整体算偏
    const size_t windowDescSize = singleSegment ? 0 : 1;
    const size_t dictIdSize = kZstdDictIdFieldSizes[descriptor & 0x03];
    // Frame_Content_Size 的宽度取决于 Single_Segment_flag 和 Descriptor 第 6~7 位
    const size_t contentSizeSize = singleSegment ? kZstdSingleSegmentSizeSizes[(descriptor >> 6) & 0x03]
                                                 : kZstdRegularSizeSizes[(descriptor >> 6) & 0x03];
    size_t pos = 5 + windowDescSize + dictIdSize + contentSizeSize;
    if (pos >= size)
    {
        return false;
    }

    // ---- 逐块扫 ----
    while (pos + 3 <= size)
    {
        // Block_Header 是 3 字节小端：最低位 = 是不是最后一块，接着 2 位 = 块类型，剩下来的高位 = 块大小
        const size_t blockHeader = static_cast<size_t>(data[pos]) |
                                   (static_cast<size_t>(data[pos + 1]) << 8) |
                                   (static_cast<size_t>(data[pos + 2]) << 16);
        pos += 3;

        const bool lastBlock = (0 != (blockHeader & 0x01));
        const unsigned blockType = static_cast<unsigned>((blockHeader >> 1) & 0x03);
        const size_t blockSize = blockHeader >> 3;

        // RLE_Block 是个特例，很容易踩：块头里的 Block_Size 记的是「解压后占多少字节」，
        // 而块里实际只存了 1 个字节。所以"要读取的长度"用 blockSize，但"游标往后挪多少"是 1。
        // 把这两个数混用会导致越界读、以及后续块的位置整体错位。
        const size_t storedSize = (1 == blockType) ? 1 : blockSize;

        if (pos + storedSize > size)
        {
            break;   // 数据后面被截断了，能抠多少算多少
        }

        if (0 == blockType)
        {
            // Raw_Block：块里的字节本身就是原样输出
            fragments.append(reinterpret_cast<const char*>(data + pos), blockSize);
        }
        else if (1 == blockType)
        {
            // RLE_Block：块里只存 1 个字节，输出时重复 blockSize 次
            if (blockSize > 0)
            {
                fragments.append(blockSize, static_cast<char>(data[pos]));
            }
        }
        else if (2 == blockType)
        {
            readZstdLiteralFragments(data + pos, blockSize, fragments, hasUnrecoverableLiterals);
        }
        else
        {
            // blockType == 3 是规范里的保留值，正常数据不该出现；出现了说明数据本身有问题，
            // 后面的块也没法再信，直接停下（前面抠到的片段照样返回）
            break;
        }

        pos += storedSize;

        if (lastBlock || fragments.size() > kMaxFragmentBytes)
        {
            break;
        }
    }

    if (fragments.size() > kMaxFragmentBytes)
    {
        fragments.resize(kMaxFragmentBytes);
    }

    return !fragments.empty();
}

// 片段可能很短（比如只有一个表情名"[抠鼻]"），所以不能套用"至少 4 字节"那种门槛，
// 这里只做一件事：控制字符占比别太高，免得把二进制垃圾当成明文片段。
inline bool looksLikePlainFragment(const std::string& text)
{
    if (text.empty())
    {
        return false;
    }

    size_t controlChars = 0;
    for (size_t i = 0; i < text.size(); ++i)
    {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        // 可打印字符、换行、制表符都算正常；UTF-8 的中文等都在 0x80 以上，也放行
        if (c >= 0x20 || c == '\n' || c == '\r' || c == '\t')
        {
            continue;
        }
        ++controlChars;
    }

    return controlChars * 10 <= text.size();
}

#endif /* WechatExporter_ZstdLiteralRecovery_h */
