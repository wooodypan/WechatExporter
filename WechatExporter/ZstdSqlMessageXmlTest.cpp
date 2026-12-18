#include <zstd.h>

#include <cctype>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace
{

struct BlobRow
{
    int mesLocalId = 0;
    int des = 0;
    int type = 0;
    std::string hex;
};

bool startsWith(const std::string& value, const std::string& prefix)
{
    return value.size() >= prefix.size() && value.compare(0, prefix.size(), prefix) == 0;
}

std::string trim(const std::string& value)
{
    std::string::size_type begin = 0;
    while (begin < value.size() && std::isspace(static_cast<unsigned char>(value[begin])))
    {
        ++begin;
    }

    std::string::size_type end = value.size();
    while (end > begin && std::isspace(static_cast<unsigned char>(value[end - 1])))
    {
        --end;
    }

    return value.substr(begin, end - begin);
}

std::string readFile(const std::string& path)
{
    std::ifstream input(path, std::ios::binary);
    if (!input)
    {
        return "";
    }

    std::ostringstream buffer;
    buffer << input.rdbuf();
    return buffer.str();
}

std::vector<std::string> splitSqlValues(const std::string& values)
{
    std::vector<std::string> columns;
    std::string current;
    bool inQuote = false;

    for (std::string::size_type i = 0; i < values.size(); ++i)
    {
        char ch = values[i];
        if (ch == '\'')
        {
            current.push_back(ch);
            if (inQuote && i + 1 < values.size() && values[i + 1] == '\'')
            {
                current.push_back(values[i + 1]);
                ++i;
            }
            else
            {
                inQuote = !inQuote;
            }
            continue;
        }

        if (ch == ',' && !inQuote)
        {
            columns.push_back(trim(current));
            current.clear();
            continue;
        }

        current.push_back(ch);
    }

    columns.push_back(trim(current));
    return columns;
}

bool parseBlobLiteral(const std::string& value, std::string& hex)
{
    if (!startsWith(value, "X'") || value.size() < 4 || value[value.size() - 1] != '\'')
    {
        return false;
    }

    hex = value.substr(2, value.size() - 3);
    return !hex.empty();
}

bool extractBlobRows(const std::string& sql, std::vector<BlobRow>& rows)
{
    static const std::string marker = "VALUES (";
    std::string::size_type pos = 0;

    while ((pos = sql.find(marker, pos)) != std::string::npos)
    {
        pos += marker.size();
        std::string::size_type end = sql.find(");", pos);
        if (end == std::string::npos)
        {
            break;
        }

        std::vector<std::string> cols = splitSqlValues(sql.substr(pos, end - pos));
        if (cols.size() >= 9)
        {
            std::string hex;
            if (parseBlobLiteral(cols[4], hex))
            {
                BlobRow row;
                row.des = std::stoi(cols[1]);
                row.mesLocalId = std::stoi(cols[3]);
                row.type = std::stoi(cols[8]);
                row.hex = hex;
                rows.push_back(row);
            }
        }

        pos = end + 2;
    }

    return !rows.empty();
}

int hexValue(char ch)
{
    if (ch >= '0' && ch <= '9')
    {
        return ch - '0';
    }
    if (ch >= 'a' && ch <= 'f')
    {
        return ch - 'a' + 10;
    }
    if (ch >= 'A' && ch <= 'F')
    {
        return ch - 'A' + 10;
    }
    return -1;
}

std::vector<unsigned char> hexToBytes(const std::string& hex)
{
    std::vector<unsigned char> bytes;
    if ((hex.size() % 2) != 0)
    {
        return bytes;
    }

    bytes.reserve(hex.size() / 2);
    for (std::string::size_type i = 0; i < hex.size(); i += 2)
    {
        int hi = hexValue(hex[i]);
        int lo = hexValue(hex[i + 1]);
        if (hi < 0 || lo < 0)
        {
            bytes.clear();
            return bytes;
        }
        bytes.push_back(static_cast<unsigned char>((hi << 4) | lo));
    }

    return bytes;
}

bool isZstdFrame(const std::vector<unsigned char>& bytes)
{
    return bytes.size() >= 4 &&
           bytes[0] == 0x28 &&
           bytes[1] == 0xB5 &&
           bytes[2] == 0x2F &&
           bytes[3] == 0xFD;
}

std::string decompressZstd(const std::vector<unsigned char>& bytes)
{
    if (!isZstdFrame(bytes))
    {
        return "";
    }

    unsigned long long size = ZSTD_getFrameContentSize(bytes.data(), bytes.size());
    if (size != ZSTD_CONTENTSIZE_ERROR &&
        size != ZSTD_CONTENTSIZE_UNKNOWN &&
        size > 0)
    {
        std::vector<char> output(static_cast<std::size_t>(size));
        std::size_t result = ZSTD_decompress(output.data(), output.size(), bytes.data(), bytes.size());
        if (!ZSTD_isError(result))
        {
            return std::string(output.data(), result);
        }
    }

    ZSTD_DStream* stream = ZSTD_createDStream();
    if (stream == NULL)
    {
        return "";
    }

    std::string output;
    if (!ZSTD_isError(ZSTD_initDStream(stream)))
    {
        ZSTD_inBuffer input = { bytes.data(), bytes.size(), 0 };
        std::vector<char> chunk(ZSTD_DStreamOutSize());

        while (input.pos < input.size)
        {
            ZSTD_outBuffer out = { chunk.data(), chunk.size(), 0 };
            std::size_t ret = ZSTD_decompressStream(stream, &out, &input);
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

    ZSTD_freeDStream(stream);
    return output;
}

std::string decompressZstdWithDict(const std::vector<unsigned char>& bytes, const std::vector<unsigned char>& dictBytes)
{
    if (!isZstdFrame(bytes) || dictBytes.empty())
    {
        return "";
    }

    ZSTD_DCtx* dctx = ZSTD_createDCtx();
    if (dctx == NULL)
    {
        return "";
    }

    std::string output;
    unsigned long long size = ZSTD_getFrameContentSize(bytes.data(), bytes.size());
    if (size != ZSTD_CONTENTSIZE_ERROR &&
        size != ZSTD_CONTENTSIZE_UNKNOWN &&
        size > 0)
    {
        std::vector<char> buf(static_cast<std::size_t>(size));
        std::size_t result = ZSTD_decompress_usingDict(
            dctx,
            buf.data(),
            buf.size(),
            bytes.data(),
            bytes.size(),
            dictBytes.data(),
            dictBytes.size());
        if (!ZSTD_isError(result))
        {
            output.assign(buf.data(), result);
        }
    }

    if (output.empty())
    {
        ZSTD_inBuffer input = { bytes.data(), bytes.size(), 0 };
        std::vector<char> chunk(ZSTD_DStreamOutSize());

        while (input.pos < input.size)
        {
            ZSTD_outBuffer out = { chunk.data(), chunk.size(), 0 };
            std::size_t ret = ZSTD_decompressStream(dctx, &out, &input);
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

bool looksLikeXml(const std::string& value)
{
    std::string trimmed = trim(value);
    return !trimmed.empty() && trimmed[0] == '<';
}

std::string resolveSqlPath(int argc, char** argv)
{
    if (argc > 1)
    {
        return argv[1];
    }

    const char* defaults[] = {
        "Chat_bebdee1d36ffccd14ce91b10850b8c82.sql",
        "../Chat_bebdee1d36ffccd14ce91b10850b8c82.sql"
    };

    for (const char* path : defaults)
    {
        std::ifstream input(path, std::ios::binary);
        if (input.good())
        {
            return path;
        }
    }

    return defaults[0];
}

std::vector<unsigned char> readBinaryFile(const std::string& path)
{
    std::ifstream input(path, std::ios::binary);
    if (!input)
    {
        return {};
    }

    return std::vector<unsigned char>(
        std::istreambuf_iterator<char>(input),
        std::istreambuf_iterator<char>());
}

} // namespace

int main(int argc, char** argv)
{
    const std::string sqlPath = resolveSqlPath(argc, argv);
    const std::vector<unsigned char> dictBytes = (argc > 2) ? readBinaryFile(argv[2]) : std::vector<unsigned char>();
    const std::string sql = readFile(sqlPath);
    if (sql.empty())
    {
        std::cerr << "failed to read sql file: " << sqlPath << std::endl;
        return 1;
    }

    std::vector<BlobRow> rows;
    if (!extractBlobRows(sql, rows))
    {
        std::cerr << "no blob rows found in: " << sqlPath << std::endl;
        return 1;
    }

    bool foundXml = false;
    for (std::vector<BlobRow>::const_iterator it = rows.cbegin(); it != rows.cend(); ++it)
    {
        std::vector<unsigned char> bytes = hexToBytes(it->hex);
        if (bytes.empty())
        {
            std::cerr << "MesLocalID=" << it->mesLocalId << " invalid hex blob" << std::endl;
            continue;
        }

        unsigned dictId = ZSTD_getDictID_fromFrame(bytes.data(), bytes.size());
        std::string decoded = decompressZstd(bytes);
        if (decoded.empty() && !dictBytes.empty())
        {
            decoded = decompressZstdWithDict(bytes, dictBytes);
        }
        if (decoded.empty())
        {
            std::cerr << "MesLocalID=" << it->mesLocalId
                      << " Type=" << it->type
                      << " DictID=" << dictId
                      << " zstd decompress failed";
            if (dictBytes.empty() && dictId != 0)
            {
                std::cerr << " (dictionary required)";
            }
            std::cerr << std::endl;
            continue;
        }

        if (!looksLikeXml(decoded))
        {
            std::cout << "MesLocalID=" << it->mesLocalId
                      << " Type=" << it->type
                      << " Des=" << it->des
                      << " DictID=" << dictId
                      << " decoded non-xml payload (" << decoded.size() << " bytes)" << std::endl;
            continue;
        }

        foundXml = true;
        std::cout << "===== MesLocalID=" << it->mesLocalId
                  << " Type=" << it->type
                  << " Des=" << it->des
                  << " DictID=" << dictId
                  << " =====" << std::endl;
        std::cout << decoded << std::endl;
    }

    if (!foundXml)
    {
        std::cerr << "no xml payload decoded from blob rows" << std::endl;
        return 2;
    }

    return 0;
}
