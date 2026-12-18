# zstd 压缩消息还原修复记录（2026-12-12）

iOS 微信新版把一部分消息正文用 zstd + 私有字典压缩后存进数据库，本项目原来解不开这些消息，
导出结果带 `[内容不完整]` 前缀、内容缺字。这次把整条链路打通了：**642 条压缩消息全部完整还原，
整个会话 2656 条消息 0 条不完整**。本文记录问题、排查过程和最终的修复点，方便以后换微信版本时照着做。

## 一、问题长什么样

- 数据库：iTunes 备份里的 `6a/6a62ab3c4346bf87a354a9adb7bf840c96801472`（MM.sqlite），
  表 `Chat_bebdee1d36ffccd14ce91b10850b8c82`
- 典型坏消息（MesSvrID `9091106071105437342`）：
  - 导出结果：`[内容不完整] 我刚问别的项目组，好像都不考虑[破涕为笑]`
  - 实际内容：`我刚问别的项目组，好像都不考虑[破涕为笑][破涕为笑][破涕为笑]`
- 该表共 2656 条消息：2014 条明文 + 642 条压缩（`WCDB_CT_Message = 2`，Message 列是 BLOB）

## 二、为什么解不开：压缩原理

微信（WCDB）从 iOS 8.0.5x 起用 **zstd + 训练字典** 压缩消息体。zstd 帧分两部分：

1. **literals（明文字节）**：可以是 Raw / RLE / 霍夫曼编码。
   其中"treeless 霍夫曼"模式的码表**存在字典里**，帧里没有 —— 这类消息没有字典就一个字节都解不出。
2. **sequences（拷贝指令）**：大量内容靠"从字典里拷贝一段"来还原，同样离不开字典。

本表 642 条压缩消息的构成：**588 条 treeless 霍夫曼、49 条 Raw literals、5 条帧内霍夫曼**。
也就是说约 92% 的消息必须拿到微信那份字典（DictID=5）才能完整还原；
剩下约 7% 能从帧里抠出不依赖字典的明文片段（这就是原来 `[内容不完整]` 残片恢复的来源）。

结论：**核心是找到微信的私有字典文件 MsgDict，别的都是次要的。**

## 三、找字典的过程

### 3.1 本机扫描全部落空（别再重复扫）

把 Mac 微信 App 整包、Group Container、主容器（86 GB 消息库）、全盘文件都扫过
zstd 字典魔数 `37 A4 30 EC`，全部 0 命中。原因后来才想明白：

- Mac / Windows 微信 4.0 的压缩**不带字典**（帧头 DictID 标志位 = 0），和 iOS 这份不通用；
- iOS IPA 里的字典是 **AES 加密**的，按明文魔数搜当然搜不到。

另外备份目录 `~/Library/Application Support/MobileSync/Backup/` 受 macOS TCC 保护，
一开始连 `ls` 都报 `Operation not permitted`，给 Qoder 授权「完全磁盘访问权限」后**立即生效，不用重启**。

### 3.2 转机：公开的解密方法

上游项目 [WechatExporter issue #202](https://github.com/BlueMatthew/WechatExporter/issues/202)
里有人（yuzeguitarist）公开了 IPA 内字典文件的解密方法：

- 文件：IPA 里的 `Payload/WeChat.app/MsgDict.zstd`（8.0.78 版为 19424 字节，AES 加密）
- 算法：**AES-256-CBC**
  - key = `md5("WCKey")` 的 hex 字符串的 **ASCII 字节**（32 字符 `235f60164a7b10fb699510eb3813be13`）
  - IV = 16 字节全 0，无填充处理（`-nopad`）
- 解出来还不是字典本体，而是一个 **zstd 压缩帧**（`28 B5 2F FD` 开头），
  **末尾带 2 字节补齐垃圾** —— 直接喂 `zstd -dc` 会报错，要先按帧实际长度截断（这份是 19422 字节）
- 再解压一次（无字典）才得到裸字典

### 3.3 提取命令（项目根目录执行，已验证）

```bash
unzip -p com.tencent.xin_414478124_8.0.78.ipa Payload/WeChat.app/MsgDict.zstd \
| openssl enc -d -aes-256-cbc \
    -K $(python3 -c "import hashlib;print(hashlib.md5(b'WCKey').hexdigest().encode().hex())") \
    -iv 00000000000000000000000000000000 -nopad \
| head -c 19422 | zstd -dc > WechatExporter/res/zstd/MsgDict.zstd
```

产物指纹（换版本重新提取后对照）：

| 项 | 值 |
| --- | --- |
| 大小 | 102400 字节 |
| 开头 | `37 A4 30 EC 05 00 00 00`（标准 zstd 字典，DictID=5） |
| MD5 | `c82eb149ab0af44c0ab98d85933ef866` |

注意：8.0.43 及更早的 IPA 里没有任何 Dict 文件（压缩是后来才上的）；
同目录的 `BrandDict / NewBrandDict` 等是表情/品牌消息字典，和 Chat 表无关。

### 3.4 验证字典

用工程自带的验证工具：

```bash
c++ -std=c++11 -I/opt/homebrew/include \
    -o /tmp/verify_msgdict WechatExporter/VerifyMsgDict.cpp \
    -L/opt/homebrew/lib -lzstd -lsqlite3
/tmp/verify_msgdict <字典路径> <数据库路径>
```

结果：**642/642 全部解压成功**。开头那条示例消息解出 108 字节：
`wxid_sxnwqa0h8q0d22:\n我刚问别的项目组，好像都不考虑[破涕为笑][破涕为笑][破涕为笑]` —— 三个表情一个不少。

字典放置与加载方式见 [WechatExporter/res/zstd/README.md](WechatExporter/res/zstd/README.md)：
放源码 `res/zstd/` 目录（folder reference，编译自动打进 App 包），或设环境变量 `WECHAT_ZSTD_DICT`（优先级最高）。

## 四、字典拿到了，为什么还是解不开：两个 bug

### 4.1 致命 bug：README.md 被当成字典，顶掉了真字典

字典放好后重新导出，仍有 69 条不完整。加临时调试日志发现：**642 个帧全部报
"Dictionary mismatch"**。而且之前统计里 572 条"正常"消息其实是 `[链接]` `[图片]` 这类
类型占位文案，把失败掩盖了 —— 不能只看正文非空就当成功。

根因在 `LoadWechatZstdDictsFromDirectory`（[WechatParser.cpp:280](WechatExporter/core/WechatParser.cpp#L280)）：
它把 `res/zstd/` 目录下**每个文件**都试着加载。zstd 的"裸内容字典"模式对任何 ≥8 字节的文件
都能加载成功（dictID 记为 0，程序按 5 号登记）。于是同目录的 `README.md` 被当成 5 号裸字典，
**覆盖了先加载的真字典**，所有帧的 DictID 校验全挂。

修复（[WechatParser.cpp:259](WechatExporter/core/WechatParser.cpp#L259)）：
**裸字典（`ZSTD_getDictID_fromDDict` 返回 0）不允许顶替已登记的标准字典**：

```cpp
bool rawFallback = (0 == ZSTD_getDictID_fromDDict(ddict));
// 登记时：
if (rawFallback && 0 != ZSTD_getDictID_fromDDict(it->second))
{
    ZSTD_freeDDict(ddict);
    return false;   // 裸字典不覆盖标准字典
}
```

修复后把 README.md 放回目录重新验证，642 条照常全部解开。

### 4.2 命令行版 bug：语言码取错，资源加载失败

CLI 一跑就报 "Failed to load resources"。原因：`getCurrentLanguageCode()` 直接返回
`std::locale("").name()`，在 macOS 上是 `"C"` / `"en_US.UTF-8"` 这类名字，
而 `res/` 下只有 `en.txt` 和 `zh-Hans.txt`，拿 locale 名去找文件必然失败。

修复（[WechatExporterCmd/WechatExporter.cpp:177](WechatExporterCmd/WechatExporter.cpp#L177)）：
locale 名以 `zh` 开头映射成 `zh-Hans`，其余一律 `en`。

## 五、重新导出时踩的坑

1. **编译**（不改 pbxproj，命令行覆盖参数）：
   - 工程里 `MACOSX_DEPLOYMENT_TARGET = 11.0` 新版 Xcode 不支持 → 命令行覆盖 `=12.0`
   - x86_64 链接缺 libimobiledevice 符号 → `ARCHS=arm64 ONLY_ACTIVE_ARCH=YES`
2. **增量缓存**：`.wxexp` 缓存会让导出器跳过重写 index.json，字典修好了输出也不变。
   把旧缓存改名挪走（`.wxexp.bak-nodict`）强制全量重导。
3. **输出位置**：JSON 新布局写在 `<输出目录>/<账号>/<会话名>/index.json`，
   根目录那个 index.json 是旧文件，别看错地方。

## 六、最终结果

- `Chat_bebdee1d36ffccd14ce91b10850b8c82`：**2656 条消息全部完整，0 条 `[内容不完整]`**
- 642 条压缩消息全部还原，type 49 的消息也能显示真实内容（如 `[File: 培训.zip]`）
- 字典是账号级通用的，该账号其余 788 个会话同样适用

## 七、本次改动清单

| 文件 | 改动 |
| --- | --- |
| `WechatExporter/res/zstd/MsgDict.zstd` | 新增，解密后的字典本体（关键资产） |
| `WechatExporter/core/WechatParser.cpp` | 裸字典不顶替标准字典（4.1 的修复） |
| `WechatExporterCmd/WechatExporter.cpp` | 语言码映射修复（4.2） |
| `WechatExporter/res/zstd/README.md` | 新增，字典放置/提取/验证说明 |

## 八、换微信版本后怎么办

1. 从对应版本 IPA 按 3.3 的命令重新提取字典（`head -c` 的截断长度按
   `ZSTD_findFrameCompressedSize` 算出的帧实际长度调整，或先解密到临时文件再用工具截断）；
2. 对照指纹确认产物是标准字典（`37 A4 30 EC` 开头）；
3. 跑 3.4 的验证工具，确认目标表压缩消息能全部解开；
4. 替换 `res/zstd/MsgDict.zstd`，清掉 `.wxexp` 缓存重新导出。

如果新版换了 DictID 或加密 key，帧头会报 Dictionary mismatch / 解出的 AES 结果不是
`28 B5 2F FD` 开头，届时需要重新分析 IPA 里的字典文件和密钥来源。