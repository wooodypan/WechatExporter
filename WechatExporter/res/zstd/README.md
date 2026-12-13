# 微信 zstd 字典（MsgDict）放这里

## 这里是干什么的

微信（WCDB）把 `Chat_xxx` 表里**一部分消息体用 zstd + 训练字典压缩**后存成 BLOB。
要解开这些消息，必须有微信的那份字典文件（一般叫 `MsgDict` / `MsgDict.zstd`，iOS 微信
App 包根目录里能找到）。

**本目录已经放好了解密后的字典**（`MsgDict.zstd`，2026-12-12 从
`com.tencent.xin_414478124_8.0.78.ipa` 提取，见下面「这份字典是怎么来的」）。
如果你导出的备份来自别的微信版本，先用验证工具确认这份字典还适用；不适用就按同样的
步骤从对应版本的 IPA 里重新提取。

## 怎么放

把**解密后的**字典文件（二进制裸字典，没有任何包装）直接拷到本目录，扩展名随便叫，
常见几种都行：`.zstd` / `.dict` / `.bin` / 无扩展名。

```
WechatExporter/res/zstd/MsgDict.zstd      ← 放这里
```

本目录（`res`）在 Xcode 工程里是 **folder reference（蓝色文件夹）**，整个目录会原样
拷进 App 包，所以放进来重新编译一次就生效，不用改任何构建配置。

跑起来后字典的落地位置是：

```
WechatExporterJSON.app/Contents/Resources/res/zstd/MsgDict.zstd
```

> 不想重新编译？直接把字典拷到上面那个路径也行（程序启动时才读字典，
> 拷完重启 App 即可）。但下次 **clean build** 会连 App 包一起重建，就没了 —— 所以
> 长期用建议放源码目录这份。

### 另一种方式：环境变量

```
WECHAT_ZSTD_DICT=/绝对路径/MsgDict.zstd open WechatExporterJSON.app
```

环境变量优先级最高，适合临时试字典。

## 怎么确认字典对不对

用工程里带的验证工具（在项目根目录执行）：

```bash
c++ -std=c++11 -I/opt/homebrew/include \
    -o /tmp/verify_msgdict WechatExporter/VerifyMsgDict.cpp \
    -L/opt/homebrew/lib -lzstd -lsqlite3
/tmp/verify_msgdict --selftest
```

`--selftest` 只验证「压缩 → 解压」这条链路本身没问题（不需要任何外部文件）。
把字典和数据库路径传进去（不带 `--selftest`），它会真的拿库里的压缩消息去试解压，
解出来的第一条消息正文会打印出来 —— 能打出正常的 `wxid_xxx:` 前缀 + 中文正文，
说明字典就是对的。

## 怎么知道程序有没有读到字典

导出时看日志：

- 读到了：`WeChat zstd dictionary loaded: DictID 5`
- 没读到：`No WeChat zstd dictionary loaded. Dictionary-compressed messages cannot be decompressed.`
- 导完有解不开的消息，日志末尾会多一句警告，写明有多少条、缺的是哪个 DictID。

## 没有字典会怎样

程序**不会崩，也不会输出空字段**，具体表现：

| 输出项 | 没有字典时的值 |
| --- | --- |
| 消息正文 | `[内容不完整] <从压缩帧里抠出来的明文片段>`；连片段都抠不出来时是 `[内容无法还原]`（这两个前缀是宏，定义在 `core/WechatCompressedText.h`，可以自己改文案） |
| `display_name` | 能从残片里认出发送者就是真实昵称；实在认不出才是 `群成员`（占位名，不再是空字符串） |
| `avatar_src` | 同上：认得出就是该成员的头像，认不出是 `Files/Portrait/DefaultAvatar.png`（默认头像，不再是空字符串） |

也就是说，**能确定发送者的消息**照常显示真实昵称和头像。被字典压缩的消息里，
有一部分能从压缩帧里抠出不依赖字典的明文片段（约占 7%），这时正文会带上
`[内容不完整] ` 前缀（宏 `WECHAT_COMPRESSED_FRAGMENT_MARKER`，文案可以自己改）提醒你"这不是完整原文"，
同时程序会拿这个残片去群成员表里
核对发送者 —— 残片里的 `wxid` 常被字典啃掉开头的 `wxid_`，核对时会自动补回来，所以昵称和头像
通常还能对上。剩下那部分（明文被霍夫曼编码、码表存在字典里）连片段都没有，才会退回占位名 + 默认头像。

## 字典长什么样（自查用）

解密后的字典是一个**裸 zstd 字典**：没有 `0xFD2FB528` 这个 zstd 帧魔数，也不是
`.zdict` 那种带字典头的格式，就是纯二进制数据（iOS 微信 8.0.x 的字典大小通常在
100KB 上下）。如果手上的文件开头就是 `28 B5 2F FD`，那它是**压缩文件**不是字典，
不能当字典用。

## 这份字典是怎么来的（2026-12-12，已验证）

来源：项目根目录的 `com.tencent.xin_414478124_8.0.78.ipa` 里的
`Payload/WeChat.app/MsgDict.zstd`（19424 字节，AES 加密）。
解密方法是公开的（[WechatExporter issue #202](https://github.com/BlueMatthew/WechatExporter/issues/202)）：

- AES-256-CBC，key = `md5("WCKey")` 的 hex 字符串的 **ASCII 字节**
  （32 字符 `235f60164a7b10fb699510eb3813be13`），IV = 16 字节全 0，无填充处理
- 解出来是一个 zstd 帧（`28 B5 2F FD` 开头），**末尾带 2 字节补齐垃圾**，
  再解压一次（无字典）才得到裸字典。`zstd -dc` 直接喂整个文件可能报错，
  先按帧实际长度截断（这份是 19422 字节）再解。

提取命令（在项目根目录执行）：

```bash
unzip -p com.tencent.xin_414478124_8.0.78.ipa Payload/WeChat.app/MsgDict.zstd \
| openssl enc -d -aes-256-cbc \
    -K $(python3 -c "import hashlib;print(hashlib.md5(b'WCKey').hexdigest().encode().hex())") \
    -iv 00000000000000000000000000000000 -nopad \
| head -c 19422 | zstd -dc > WechatExporter/res/zstd/MsgDict.zstd
```

产物指纹（换版本重新提取后对照）：102400 字节，开头 `37 A4 30 EC 05 00 00 00`
（标准 zstd 字典，DictID=5），MD5 `c82eb149ab0af44c0ab98d85933ef866`。

验证结果：`Chat_bebdee1d36ffccd14ce91b10850b8c82` 表里 642 条压缩消息
（帧头全部要求 DictID=5）用这份字典 **642/642 全部解压成功**。

同目录的 `BrandDict / NewBrandDict / BrandExtDict / NewBrandExtDict` 用同一
key+IV 也能解出 zstd 帧，但那是表情/品牌消息用的字典，和 Chat 表无关。
8.0.43 及更早的 IPA 里没有任何 Dict 文件（压缩是后来才上的）。
Windows / macOS 微信 4.0 的消息压缩**不带字典**（帧头 DictID 标志位=0），
和 iOS 这份 DictID=5 字典不通用。

## 本机已排查记录（2026-09-19 的历史记录，结论已被上面推翻）

当时为了找明文字典，把本机能看的地方都扫了一遍（全文件搜 zstd 字典魔数 `37 A4 30 EC`），
没找到——因为 IPA 里的字典是加密的，搜魔数搜不到。明细留档，别重复扫：

| 查过的地方 | 方法 | 结果 |
| --- | --- | --- |
| `/Applications/WeChat.app` 整包（825 MB） | 逐文件搜字典魔数 | ❌ 仅 1 处误报：主二进制 offset `0x2611ACF`，DictID=4186114420，`ZSTD_createDDict` 加载失败 |
| Mac 微信 Group Container（`5A4RE8SF68.com.tencent.xinWeChat`） | 全扫 | ❌ 只有 4 KB 元数据，微信没往这个容器落数据 |
| Mac 微信主容器（`~/Library/Containers/com.tencent.xinWeChat`，86 GB） | 搜 `*dict*` 文件名 + 定点扫消息库 | ❌ 没有任何文件名含 dict；`Message/msg_0..9.db`（约 1.3 GB）及各小目录全部 0 命中 |
| 全盘（Downloads / Desktop / Documents / Applications） | 搜 `*MsgDict*`、`*wechat*dict*`、`*.ipa` | ❌ 一个都没有 |
| 项目目录 | 搜 `*.zstd`、`*.dict`、`MsgDict*`、`*.bin` | ❌ 没有 |
| iOS 备份（`~/Library/Application Support/MobileSync/Backup/…`） | 直接读 | ⛔ 整个目录被 macOS TCC 保护，当前进程没有「完全磁盘访问权限」，连 `ls` 都报 `Operation not permitted` |

两个额外发现（**都不是字典，别误当**）：

- `WeChat.app/Contents/Resources/RecDict_12043`（47 KB，内容是 `的 / 一 / 是 / 中 / 么 / 有 …`
  一行一个词）—— 这是**中文分词词表**，和 zstd 压缩没关系。
- Mac 微信的 `Message/msg_*.db` 是**加密**的（`sqlite3` 报 `file is not a database`），
  没密钥读不出结构，也就没法从里面反推字典。

所以想让压缩消息完整还原，只能从**别处**拿到解密后的 `MsgDict`（越狱设备、别人已解好的文件、
或其他能拿到明文的应用包）。拿到后放进本目录（或设 `WECHAT_ZSTD_DICT`），先跑上面的验证工具
确认能解开，再导出就完整了。
