#include <zstd.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

// Extract zstd dictionary from WeChat binary and optionally test decompression.
//
// Usage:
//   ./extract_dict <wechat_binary> <output_dict_file> [test_hex_blob]
//
// The WeChat macOS binary embeds one or more zstd dictionaries.
// This tool scans for the zstd dict magic (0xEC30A437) and extracts
// the dictionary whose DictID matches what the compressed frames need (typically 5).
//
// Common paths:
//   /Applications/WeChat.app/Contents/MacOS/WeChat
//   /Applications/WeChat.app/Contents/Frameworks/WCDB.framework/Versions/A/WCDB

static const uint8_t DICT_MAGIC[4] = {0x37, 0xA4, 0x30, 0xEC};

struct DictCandidate
{
    long offset;
    uint32_t dictId;
    size_t estimatedSize;
};

static size_t estimateDictSize(const uint8_t* data, size_t maxLen)
{
    // A zstd formatted dictionary:
    //   magic(4) + dictID(4) + entropy_tables(variable) + content(variable)
    // There's no explicit size field. We use ZSTD_createDDict to validate.
    // Try increasing sizes until ZSTD rejects it.
    // In practice WeChat dicts are 10-110KB.

    // Binary search for the largest valid prefix
    size_t lo = 8, hi = maxLen < 256 * 1024 ? maxLen : 256 * 1024;
    size_t best = 0;

    while (lo <= hi)
    {
        size_t mid = (lo + hi) / 2;
        ZSTD_DDict* dd = ZSTD_createDDict(data, mid);
        if (dd)
        {
            unsigned did = ZSTD_getDictID_fromDDict(dd);
            ZSTD_freeDDict(dd);
            if (did != 0)
            {
                best = mid;
                lo = mid + 1;
                continue;
            }
        }
        hi = mid - 1;
    }

    return best;
}

int main(int argc, char** argv)
{
    if (argc < 3)
    {
        fprintf(stderr, "Usage: %s <wechat_binary> <output_dict> [target_dict_id]\n", argv[0]);
        fprintf(stderr, "  target_dict_id defaults to 5\n");
        fprintf(stderr, "\nExample:\n");
        fprintf(stderr, "  %s /Applications/WeChat.app/Contents/MacOS/WeChat wechat_dict.bin 5\n", argv[0]);
        return 1;
    }

    const char* binPath = argv[1];
    const char* outPath = argv[2];
    uint32_t targetDictId = (argc > 3) ? (uint32_t)atoi(argv[3]) : 5;

    FILE* f = fopen(binPath, "rb");
    if (!f)
    {
        fprintf(stderr, "Cannot open: %s\n", binPath);
        return 1;
    }

    fseek(f, 0, SEEK_END);
    long fsize = ftell(f);
    fseek(f, 0, SEEK_SET);

    printf("Scanning %s (%ld MB) for zstd dictionaries...\n", binPath, fsize / (1024 * 1024));

    std::vector<uint8_t> data(fsize);
    if (fread(data.data(), 1, fsize, f) != (size_t)fsize)
    {
        fprintf(stderr, "Read error\n");
        fclose(f);
        return 1;
    }
    fclose(f);

    std::vector<DictCandidate> candidates;
    for (long i = 0; i <= fsize - 8; i++)
    {
        if (memcmp(data.data() + i, DICT_MAGIC, 4) == 0)
        {
            DictCandidate c;
            c.offset = i;
            c.dictId = *(uint32_t*)(data.data() + i + 4);
            c.estimatedSize = 0;
            candidates.push_back(c);
        }
    }

    printf("Found %zu dictionary magic occurrences\n", candidates.size());

    bool extracted = false;
    for (auto& c : candidates)
    {
        size_t maxLen = (size_t)(fsize - c.offset);
        printf("  offset=0x%lx DictID=%u ... ", c.offset, c.dictId);

        c.estimatedSize = estimateDictSize(data.data() + c.offset, maxLen);
        if (c.estimatedSize == 0)
        {
            printf("invalid (not loadable)\n");
            continue;
        }

        printf("size=%zu bytes", c.estimatedSize);

        if (c.dictId == targetDictId)
        {
            printf(" <-- TARGET MATCH\n");
            FILE* out = fopen(outPath, "wb");
            if (!out)
            {
                fprintf(stderr, "Cannot write: %s\n", outPath);
                return 1;
            }
            fwrite(data.data() + c.offset, 1, c.estimatedSize, out);
            fclose(out);
            printf("  Saved to %s\n", outPath);
            extracted = true;
            break;
        }
        else
        {
            printf("\n");
        }
    }

    if (!extracted)
    {
        // If no exact DictID match, try the first valid dictionary anyway
        // (ZSTD_decompress_usingDict doesn't enforce DictID matching)
        printf("\nNo dictionary with DictID=%u found.\n", targetDictId);
        printf("Trying all valid dictionaries for decompression test...\n");

        for (auto& c : candidates)
        {
            if (c.estimatedSize == 0) continue;

            FILE* out = fopen(outPath, "wb");
            fwrite(data.data() + c.offset, 1, c.estimatedSize, out);
            fclose(out);
            printf("  Saved DictID=%u (size=%zu) to %s for testing\n",
                   c.dictId, c.estimatedSize, outPath);
            extracted = true;
            break;
        }
    }

    if (!extracted)
    {
        fprintf(stderr, "No usable dictionary found in binary.\n");
        fprintf(stderr, "\nThe dictionary might be:\n");
        fprintf(stderr, "  1. In a different binary (try WCDB.framework)\n");
        fprintf(stderr, "  2. A raw dictionary without standard header\n");
        fprintf(stderr, "  3. Generated at runtime from training data\n");
        return 2;
    }

    printf("\nNow run the test:\n");
    printf("  ./zstd_test Chat_bebdee1d36ffccd14ce91b10850b8c82.sql %s\n", outPath);

    return 0;
}
