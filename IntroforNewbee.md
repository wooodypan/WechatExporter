# WechatExporter 新手指南：导出微信聊天记录是怎么工作的？

by Qwen3.8 max

这篇文档面向编程新手，用大白话讲清楚这个项目的核心逻辑：**如何从 iPhone 备份里把微信聊天记录提取出来，导出成网页（HTML）或文本（TXT）**。

阅读时你不需要懂每一行代码，只要理解"数据从哪来、经过哪些加工、最后到哪去"就够了。

---

## 0. 先搞清楚几个背景概念

在开始之前，先认识几个关键词：

| 名词 | 是什么 |
|------|--------|
| **iOS 备份** | 用 iTunes（或爱思助手等工具）备份 iPhone 时，电脑硬盘上生成的一堆文件。微信的聊天记录数据库也在里面。默认位置：`~/Library/Application Support/MobileSync/Backup` |
| **SQLite** | 一种"单文件数据库"。一个 `.sqlite` 文件就是一张张表格，可以用 SQL 语句查询。微信把联系人、消息都存在这种文件里 |
| **Manifest.db** | 备份的"目录索引"。备份里的文件全部被改成了乱码名（SHA1 哈希），只有查这个索引才知道"微信的某个文件对应备份里的哪个乱码文件" |
| **ZSTD** | 一种压缩算法。新版微信把消息内容压缩后再存进数据库，读到后要先解压 |
| **模板（Template）** | 带占位符的 HTML 片段，比如 `msg.html` 里写着 `%%NAME%%`、`%%CONTENT%%`，导出时把占位符替换成真实内容，就得到一条消息的网页 |

**一个重要事实**：本工具**不连接手机**，也**不需要破解密码**——它只读取已经备份到电脑上的数据。iOS 备份中的微信数据库是明文的 SQLite，可以直接打开（如果备份本身是加密的，程序会拒绝处理）。

---

## 1. 全局视角：五步流水线

整个导出过程可以想象成一条流水线，分五步：

```
① 找备份          ② 找账号和会话        ③ 逐条读消息         ④ 解析每条消息        ⑤ 套模板输出
 扫描备份目录   →   打开微信数据库，  →   用 SQL 查询消息表， →  文本/图片/语音/视频 →  替换 HTML 占位符，
 读 Manifest.db     列出登录过的微信      遇到压缩的先解压       分类型分别处理         写出 index.html
                    账号和聊天会话
```

下面逐步拆解，并告诉你每一步对应哪些代码文件。

---

## 2. 第一步：找到备份（UI 层）

**用户操作**：打开 App，界面上有个"备份"下拉框。

**代码做了什么**：

- `WechatExporter/ViewController.mm` 的 `viewDidLoad` 启动时，调用 `ManifestParser::parse`（在 `core/ITunesParser.cpp`）扫描备份目录。
- 判断一个文件夹是不是有效备份很简单：里面同时有 `Info.plist`、`Manifest.plist`、`Manifest.db` 三个文件就算（`isValidBackupItem`）。
- 从 `Info.plist` 读出设备名称、备份时间、是否加密，包装成一个 `BackupItem` 对象，显示在下拉框里。

**用户选了备份之后**（`handlePopupButton:`）：

- 如果备份是加密的 → 弹窗拒绝。
- 否则在后台线程创建一个临时的 `Exporter` 对象，调用 `loadUsersAndSessions()` 去备份里找微信账号和会话（第二步），拿到结果后填充"账号下拉框"和"会话列表"（由 `SessionDataSource.mm` 负责在表格里显示）。

---

## 3. 第二步：在备份里找到微信的数据

这一步是最"绕"的，因为备份里的文件名全是乱码。核心工具是 `ITunesDb` 类（`core/ITunesParser.h/cpp`）。

### 3.1 乱码文件名怎么还原？

备份里每个文件的真实路径规则是：

```
备份目录 / fileID的前2个字符 / fileID
```

`fileID` 记录在 `Manifest.db` 的 `Files` 表里，同时记录了它的"虚拟路径"（比如 `Documents/xxx/MM.sqlite`）。`ITunesDb::load` 把某个"域"（domain）下的所有文件记录读进内存，之后调用 `findRealPath("虚拟路径")` 就能找到真实文件，`copyFile` 就能把它拷出来。

微信的数据分布在两个域里（见 `Exporter::loadITunes`）：

- `AppDomain-com.tencent.xin` —— 微信自己的沙盒（Documents、Library）
- `AppDomainGroup-group.com.tencent.xin` —— 微信的共享容器（session 数据等）

### 3.2 有哪些微信账号登录过？

`LoginInfo2Parser::parse`（`core/WechatParser.cpp`）负责找账号，它有三条路，互相补充：

1. 读 `Documents/LoginInfo2.dat`——这是一个 protobuf 格式的文件，里面记录了每个登录过的账号的用户名（usrName）、微信 ID（wxid）、昵称。
2. 扫描 `Documents/` 下的文件夹——每个微信账号有一个自己的文件夹，**文件夹名 = md5(账号用户名)**。里面有 `DB/MM.sqlite` 的就算有效账号。
3. 读账号的设置文件（plist 或 MMKV 格式），补全昵称和头像。

### 3.3 每个账号聊过哪些天？

`SessionsParser::parse`（同样在 `WechatParser.cpp`）：

1. 打开 `session/session.db`，查 `SessionAbstract` 表，每一行是一个会话（和谁的聊天），得到会话对象 `Session`。
2. 微信的消息分散在多个数据库文件里：`DB/message_0.sqlite`、`message_1.sqlite`……程序逐个打开，查 `sqlite_master`（SQLite 的"表清单"），找到名字形如 `Chat_<会话的md5哈希>` 的表——**每个会话对应一张消息表**。
3. 用 `SELECT COUNT(*)` 数出每个会话有多少条消息，再取最后一条消息做预览，显示在界面上。

顺便还会读 `WCDB_Contact.sqlite` 拿到联系人备注名（`FriendsParser::parseWcdb`），这样界面上显示的是"备注名"而不是一串 wxid。

---

## 4. 第三步：逐条读消息

**用户操作**：在表格里勾选想导出的会话，点"导出"按钮。

**代码做了什么**（`ViewController.mm` 的 `btnExportClicked:` → `run:`）：

1. 从界面配置（`AppConfiguration`）构造 `ExportOption`——导出格式（HTML/TXT/JSON）、是否倒序、是否分页、是否增量导出等。
2. 收集勾选的"账号 → 会话"映射（`SessionDataSource.getSelectedUserAndSessions:`）。
3. 创建 `Exporter`，调用 `run()`，在**后台线程**里执行 `runImpl`（`core/Exporter.cpp`），界面通过回调（`onSessionProgress` 等）更新进度条。

`runImpl` 的主循环是：

```
for 每个勾选的账号:
    exportUser(...)          # 建输出文件夹、导联系人 CSV
    for 每个勾选的会话:
        exportSession(...)   # 真正导消息的地方
```

`exportSession` 里读消息的方式（`SessionParser::MessageEnumerator`）：

```sql
SELECT CreateTime, Des, MesLocalID, Message, Type, ...
FROM Chat_<会话哈希>
ORDER BY CreateTime
```

`nextMessage()` 每次取一行，就是一张 `WXMSG` 消息对象：时间、内容、类型、发送方向（`Des=0` 表示是我发的）。

**解压环节**：新版微信的 `Message` 列可能是 ZSTD 压缩的二进制。`decodeMessageContent`（`WechatParser.cpp`）先检查文件头魔数 `28 B5 2F FD`，是压缩的就用 `ZSTD_decompress` 解压，然后再处理编码（UTF-16 转 UTF-8），最终得到可读的文本或 XML 字符串。

---

## 5. 第四步：按消息类型解析（MessageParser）

一条消息的 `Type` 字段决定了它是什么，`MessageParser::parse`（`core/MessageParser.cpp`）就是一个大的"分发器"：

| Type | 含义 | 处理方式 |
|------|------|----------|
| 1 | 文本 | 直接用，把 emoji 代码转成表情图片 |
| 3 | 图片 | 从备份里拷出 `Img/<会话哈希>/<消息ID>.pic_hd` 等文件，存到输出的 `Files/` 目录 |
| 34 | 语音 | 微信语音是 SILK 或 AMR 格式，程序先转成 PCM，再转成 MP3，浏览器才能播放 |
| 43 / 62 | 视频 | 拷贝 mp4 文件和缩略图 |
| 47 | 表情包 | 解析 XML 拿到表情信息 |
| 48 | 位置 | 解析 XML 拿到经纬度和地名 |
| 49 | 应用消息 | 最复杂的一类：内容是一段 XML（`<appmsg>`），用 `XmlParser`（libxml2 封装）解析后再细分——链接分享、文件、转账、红包、拍一拍、**引用回复**、**合并转发的聊天记录**（递归解析） |
| 50 / 52 | 通话 / 状态 | 生成"语音通话"之类的提示文字 |
| 10000 | 系统消息 | "xxx 撤回了一条消息"、"你已添加了 xxx" 等灰色提示 |

每条消息解析完，除了内容本身，还会确定：

- **发送者是谁**：群聊消息的原文以 `wxid:\n` 开头，先剥掉前缀拿到发送人，再查联系人得到显示名。
- **左右对齐**：我发的靠右，别人发的靠左。
- **头像**：把发送者的头像图片拷到输出目录。

解析结果装进一个 `TemplateValues` 对象——本质上是"模板名 + 一堆 `%%键%% → 值` 的映射"。

> 顺便说明：仓库里的 `MessageParser_06071604.cpp`、`WechatParser_1740.cpp` 这类带时间戳的文件是开发过程中的**历史快照**，没有加入编译目标，读代码时忽略即可。真正生效的是 `MessageParser.cpp` 和 `WechatParser.cpp`。

---

## 6. 第五步：套模板，输出文件（Exporter）

最后一棒在 `core/Exporter.cpp` 的 `exportMessage` / `buildContentFromTemplateValues`：

1. **模板替换**：模板文件放在 `WechatExporter/res/templates/`（frame.html、msg.html、image.html、audio.html、video.html 等 20 多个）。把 `%%CONTENT%%`、`%%NAME%%` 这些占位符替换成上一步得到的真实值，就生成了一条消息的 HTML 片段。
2. **分页与异步加载**：如果消息很多，`Pager` 会把消息切成一页页，每页写成一个 `Files/Data/msg-N.js` 文件，网页滚动时再动态加载（避免一个几千兆的 HTML 卡死浏览器）。
3. **组装最终页面**：所有消息片段套进 `frame.html` 大模板，写出该会话的 `index.html`；再为每个账号生成一个会话列表页；TXT 模式则改用纯文本模板。
4. **增量导出**：导出记录存在输出目录的 `.wxexp/wxexp.dat`（一个内部 SQLite），记住每个会话已导出到哪条消息。下次增量导出时只处理新消息，旧的直接复用。

**输出目录大致长这样**：

```
输出目录/
├── index.html              # 总入口：账号列表
├── 账号显示名/
│   ├── index.html          # 该账号的会话列表
│   ├── Contact.csv         # 联系人
│   ├── 会话名/
│   │   ├── index.html      # 聊天记录页面
│   │   └── Files/          # 图片、语音(mp3)、视频
│   └── .wxexp/             # 增量导出的存档
```

---

## 7. 关键数据结构速查（core/WechatObjects.h）

- **`Friend`**：一个联系人/群。核心字段 `usrName`（如 `wxid_xxx`，群是 `xxx@chatroom`）、`uidHash = md5(usrName)`（用于定位文件夹和消息表名）、显示名、头像。
- **`Session`**（继承自 `Friend`）：一个会话。额外记录消息数、最后一条消息、所在的数据库文件（`message_N.sqlite`）。消息表名 = `"Chat_" + 会话哈希`。
- **`WXMSG`**：一条消息。时间、内容（已解码的文本或 XML）、类型、消息 ID、发送方向。
- **`BackupItem`**：一个备份。设备名、备份时间、路径、是否加密。
- **`ExportOption`**：导出选项，本质是一个 64 位整数，每一位代表一个开关（HTML/TXT/JSON、倒序、分页、增量……）。

---

## 8. 完整调用链（一张图记住全部）

```
[选备份]  ViewController.viewDidLoad
            └─ ManifestParser::parse          扫描备份目录，读 Info.plist
[选账号]  ViewController.handlePopupButton:
            └─ Exporter::loadUsersAndSessions
                 ├─ loadITunes                读 Manifest.db，建立"虚拟路径→真实文件"索引
                 ├─ LoginInfo2Parser::parse   找登录过的微信账号
                 └─ SessionsParser::parse     打开 session.db + message_N.sqlite，找会话和消息数
[点导出]  ViewController.btnExportClicked: → run:
            └─ Exporter::run → runImpl (后台线程)
                 └─ exportUser (每个账号)
                      └─ exportSession (每个会话)
                           ├─ MessageEnumerator::nextMessage   SQL 查 Chat_<哈希> 表
                           ├─ decodeMessageContent             ZSTD 解压 + 编码转换
                           ├─ MessageParser::parse             按 Type 分发解析（图片/语音/视频/XML…）
                           │    └─ ITunesDb::copyFile          从备份拷出图片、语音、视频
                           └─ exportMessage                    模板 %%占位符%% 替换 → index.html
[完成]    ViewController.onComplete → 打开输出目录
```

---

## 9. 命令行版本（WechatExporterCmd）

同一个项目还有一个命令行版（`WechatExporterCmd/WechatExporter.cpp`），核心逻辑与 GUI **完全共用同一套 `Exporter` 代码**，区别只是入口：

- 没有图形界面，所有信息靠命令行参数指定：`--backup`（备份目录）、`--output`（输出目录）、`--account`（账号显示名）、`--session`（会话名）、`--format`（格式）等。
- 不扫描备份列表、不自动发现账号，参数给错了就直接报错。
- 进度直接打印到终端，`run()` 之后阻塞等待完成。

---

## 10. 新手常见疑问

**Q：为什么程序读不到我的备份？**
A：备份默认在 `~/Library/Application Support/MobileSync/Backup`。macOS 上访问这个目录需要"完全磁盘访问权限"（Full Disk Access），程序启动时会检查并提示你去系统设置里开启。

**Q：为什么加密备份不能导出？**
A：加密备份里的文件被 iTunes 用密码加密了，程序没有实现解密，所以直接拒绝。解决方法：用 iTunes 重新做一个**不加密**的备份。

**Q：为什么导出的语音是 MP3，微信里却是 .aud / .silk？**
A：微信语音用的是 SILK（或 AMR）编码，浏览器放不了。程序内置了转换：SILK/AMR → PCM（原始音频）→ MP3。

**Q：我想改导出的网页样式，该动哪里？**
A：改 `WechatExporter/res/templates/` 下的 HTML 模板即可，不用动 C++ 代码。

**Q：带时间戳后缀的 .cpp 文件（如 `WechatParser_1740.cpp`）要读吗？**
A：不用。它们是开发过程的中间快照，没有参与编译。

---

## 11. 建议的阅读顺序

想深入代码的新手，建议按数据流动的顺序读：

1. `core/WechatObjects.h` —— 先认识 Friend / Session / WXMSG 这几个"名词"。
2. `core/ITunesParser.cpp` —— 理解备份文件索引（Manifest.db、copyFile）。
3. `core/WechatParser.cpp` —— 账号发现、会话解析、消息枚举、ZSTD 解压。
4. `core/MessageParser.cpp` —— 各种消息类型怎么解析（重点看 `parse` 的分发逻辑）。
5. `core/Exporter.cpp` —— 模板替换、分页、输出组织。
6. `ViewController.mm` / `SessionDataSource.mm` —— 最后看 UI 层如何把上面这些串起来。
