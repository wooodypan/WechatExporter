#include <zstd.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <string>
#include <sys/stat.h>
#include <vector>

// Scan a directory tree for zstd dictionary files (magic: 0xEC30A437).
// Usage: ./find_zstd_dict <directory> [target_dict_id]

static const uint8_t DICT_MAGIC[4] = {0x37, 0xA4, 0x30, 0xEC};

bool checkFile(const std::string& path, uint32_t targetDictId)
{
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return false;

    uint8_t header[8];
    if (fread(header, 1, 8, f) != 8)
    {
        fclose(f);
        return false;
    }
    fclose(f);

    if (memcmp(header, DICT_MAGIC, 4) != 0) return false;

    uint32_t dictId = header[4] | (header[5] << 8) | (header[6] << 16) | (header[7] << 24);

    struct stat st;
    stat(path.c_str(), &st);

    printf("  FOUND: %s\n", path.c_str());
    printf("         DictID=%u, size=%lld bytes\n", dictId, (long long)st.st_size);

    if (targetDictId != 0 && dictId == targetDictId)
    {
        printf("         *** TARGET MATCH (DictID=%u) ***\n", targetDictId);

        // Verify it's loadable
        f = fopen(path.c_str(), "rb");
        std::vector<uint8_t> data(st.st_size);
        fread(data.data(), 1, st.st_size, f);
        fclose(f);

        ZSTD_DDict* dd = ZSTD_createDDict(data.data(), data.size());
        if (dd)
        {
            unsigned verified = ZSTD_getDictID_fromDDict(dd);
            printf("         Verified loadable, DictID=%u\n", verified);
            ZSTD_freeDDict(dd);
            return true;
        }
        printf("         WARNING: failed to load as ZSTD_DDict\n");
    }
    return (targetDictId == 0);
}

void scanDir(const std::string& dir, uint32_t targetDictId, int depth)
{
    if (depth > 8) return;

    DIR* d = opendir(dir.c_str());
    if (!d) return;

    struct dirent* entry;
    while ((entry = readdir(d)) != nullptr)
    {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
            continue;

        std::string path = dir + "/" + entry->d_name;
        struct stat st;
        if (stat(path.c_str(), &st) != 0) continue;

        if (S_ISDIR(st.st_mode))
        {
            scanDir(path, targetDictId, depth + 1);
        }
        else if (S_ISREG(st.st_mode) && st.st_size >= 8 && st.st_size <= 512 * 1024)
        {
            checkFile(path, targetDictId);
        }
    }
    closedir(d);
}

int main(int argc, char** argv)
{
    if (argc < 2)
    {
        fprintf(stderr, "Usage: %s <directory> [target_dict_id]\n", argv[0]);
        fprintf(stderr, "  Scans for zstd dictionary files (magic 0xEC30A437)\n");
        fprintf(stderr, "  target_dict_id defaults to 5\n");
        return 1;
    }

    std::string dir = argv[1];
    uint32_t targetDictId = (argc > 2) ? (uint32_t)atoi(argv[2]) : 5;

    printf("Scanning: %s\n", dir.c_str());
    printf("Looking for zstd dictionaries (target DictID=%u)\n\n", targetDictId);

    scanDir(dir, targetDictId, 0);

    printf("\nDone.\n");
    return 0;
}
