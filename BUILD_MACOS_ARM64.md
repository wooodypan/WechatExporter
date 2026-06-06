# macOS M系列芯片（arm64）编译说明

## 环境要求
- macOS 11.0+（Apple Silicon M系列芯片）
- Xcode 14+（含命令行工具）
- Homebrew（安装在 `/opt/homebrew`）

## 安装步骤

### 第一步：安装 Homebrew 依赖

```bash
brew install protobuf jsoncpp opencore-amr libimobiledevice libplist libusbmuxd lame
```

安装后，Homebrew 会提供以下 arm64 动态库：
- `libprotobuf.dylib` - Protocol Buffers
- `libjsoncpp.dylib` - JSON 解析
- `libopencore-amrnb.dylib` - AMR-NB 音频解码
- `libimobiledevice-1.0.6.dylib` - iOS 设备通信
- `libimobiledevice-glue-1.0.0.dylib` - 依赖
- `libplist-2.0.4.dylib` - plist 解析
- `libusbmuxd-2.0.7.dylib` - USB 多路复用
- `libmp3lame.0.dylib` - MP3 编码
- `libssl.3.dylib` / `libcrypto.3.dylib` - OpenSSL（随 libimobiledevice 安装）

### 第二步：编译 SILK SDK（微信语音解码）

```bash
cd /path/to/WechatExporter  # 项目根目录
git clone https://github.com/collects/silk.git
cd silk
make lib CFLAGS="-Wall -O3 -arch arm64 -Iinterface -Isrc -Itest" CC=clang
sudo cp libSKP_SILK_SDK.a /opt/homebrew/lib/
```

### 第三步：准备动态库目录

创建项目所需的动态库目录并复制 arm64 库文件：

```bash
cd /path/to/WechatExporter  # 项目根目录
mkdir -p releases/windows-libs/x64/rel/bin
mkdir -p releases/windows-libs/include/silk

# 复制动态库（注意：复制实际文件，不是软链接）
OPENSSL_VER=$(ls /opt/homebrew/Cellar/openssl@3/ | tail -1)

cp /opt/homebrew/Cellar/libimobiledevice/1.4.0/lib/libimobiledevice-1.0.6.dylib \
   releases/windows-libs/x64/rel/bin/libimobiledevice-1.0.6.dylib

cp /opt/homebrew/Cellar/libimobiledevice-glue/1.3.2/lib/libimobiledevice-glue-1.0.0.dylib \
   releases/windows-libs/x64/rel/bin/libimobiledevice-glue-1.0.0.dylib

cp /opt/homebrew/Cellar/lame/3.100/lib/libmp3lame.0.dylib \
   releases/windows-libs/x64/rel/bin/libmp3lame.0.dylib

cp /opt/homebrew/Cellar/libplist/2.7.0/lib/libplist-2.0.4.dylib \
   releases/windows-libs/x64/rel/bin/libplist-2.0.3.dylib

cp /opt/homebrew/Cellar/libusbmuxd/2.1.1/lib/libusbmuxd-2.0.7.dylib \
   releases/windows-libs/x64/rel/bin/libusbmuxd-2.0.6.dylib

cp "/opt/homebrew/Cellar/openssl@3/${OPENSSL_VER}/lib/libcrypto.3.dylib" \
   releases/windows-libs/x64/rel/bin/libcrypto.1.1.dylib

cp "/opt/homebrew/Cellar/openssl@3/${OPENSSL_VER}/lib/libssl.3.dylib" \
   releases/windows-libs/x64/rel/bin/libssl.1.1.dylib

chmod 644 releases/windows-libs/x64/rel/bin/*.dylib
```

### 第四步：复制 SILK 头文件

```bash
cd /path/to/WechatExporter/silk
cp interface/SKP_Silk_SDK_API.h  ../releases/windows-libs/include/silk/
cp interface/SKP_Silk_typedef.h  ../releases/windows-libs/include/silk/
cp interface/SKP_Silk_errors.h   ../releases/windows-libs/include/silk/
cp interface/SKP_Silk_control.h  ../releases/windows-libs/include/silk/
cp src/SKP_Silk_SigProc_FIX.h   ../releases/windows-libs/include/silk/
cp src/SKP_Silk_resampler_structs.h ../releases/windows-libs/include/silk/
cp src/*.h ../releases/windows-libs/include/silk/
```

### 第五步：在 Xcode 中编译

```bash
cd /path/to/WechatExporter
xcodebuild -workspace WechatExporter.xcworkspace \
           -scheme WechatExporter \
           -configuration Debug \
           build
```

或直接在 Xcode 中打开 `WechatExporter.xcworkspace` 进行编译。

---

## 已修改的工程配置（project.pbxproj）

以下配置已针对 arm64/Homebrew 环境更新：

| 设置项 | 原值 | 新值 |
|--------|------|------|
| `CLANG_CXX_LANGUAGE_STANDARD` | `gnu++14` | `gnu++17`（abseil 需要 C++17）|
| `HEADER_SEARCH_PATHS` | `/usr/local/include/` | `/opt/homebrew/include/` |
| `LIBRARY_SEARCH_PATHS` | `/usr/local/lib` | `/opt/homebrew/lib` |
| `OTHER_LDFLAGS -L` | `/usr/local/lib` | `/opt/homebrew/lib` |
| `MACOSX_DEPLOYMENT_TARGET` | `10.10` | `11.0` |
| 新增 `OTHER_LDFLAGS` | — | `-labsl_strings -labsl_log_internal_message -labsl_log_internal_check_op` 等 |

---

## 已修改的源代码

### 1. `WechatExporter/core/RawMessage.h`
- 将 `#include <google/protobuf/stubs/strutil.h>` 替换为 `#include <absl/strings/escaping.h>`
  （protobuf 34.x 移除了 `strutil.h`，相关功能迁移至 abseil）

### 2. `WechatExporter/core/RawMessage.cpp`
- `UnescapeCEscapeString(str)` → `absl::CUnescape(str, &result)`
- `uf.length_delimited().c_str()` → `uf.length_delimited().data()`（返回类型变为 `string_view`）
- `GOOGLE_CHECK(...)` → `assert(...)`（protobuf 34.x 移除了 `GOOGLE_CHECK` 宏）

### 3. `WechatExporter/core/ITunesParser.cpp` 和 `WechatParser.cpp`
- `plist_from_memory(data, size, &node)` → `plist_from_memory(data, size, &node, NULL)`
  （libplist 2.4+ 新增了第四个 `format` 参数）

### 4. `WechatExporter/core/IDeviceBackup.cpp`
- 将本地 `enum plist_format_t` 重命名为 `enum local_plist_format_t`（与 libplist 2.4+ 的 typedef 冲突）
- `plist_from_memory` 同上修改

### 5. `WechatExporter/core/MbdbReader.h`
- `std::ifstream::streampos` → `std::streampos`（C++17 中不再支持嵌套类型写法）

### 6. `WechatExporter/core/Utils_audio.cpp` 和 `AsyncTask.cpp`
- 将 `#include <cassert>` 从 `#ifdef _WIN32` 块中移出（macOS 也需要此头文件）

### 7. `WechatExporter/HttpHelper.mm`
- 新增 `__arm64__` / `__aarch64__` 架构检测（原代码只处理 PPC 和 Intel）

---

## 注意事项

1. **库版本兼容**：`releases/windows-libs/x64/rel/bin/` 中的文件名保持原名（如 `libplist-2.0.3.dylib`），但实际内容是新版本库（2.0.4），仅作为 Xcode 引用用。
2. **OpenSSL 版本**：原工程引用 OpenSSL 1.1，现在使用 OpenSSL 3（通过 libimobiledevice 依赖），功能兼容。
3. **abseil 库**：protobuf 34.x 强依赖 abseil，需要显式链接多个 `libabsl_*` 库。
4. **SILK SDK**：必须从源码编译，Homebrew 无预编译包。
