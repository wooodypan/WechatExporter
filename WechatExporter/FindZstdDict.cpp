#include <zstd.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <errno.h>
#include <string>
#include <sys/stat.h>
#include <vector>

// Scan a directory tree for zstd dictionary data at ANY offset inside files.
// The dictionary may be stored as a BLOB inside SQLite DBs, not as a standalone file.
// Usage: ./find_zstd_dict <directory> [target_dict_id]

static const uint8_t DICT_MAGIC[4] = {0x37, 0xA4, 0x30, 0xEC};
static int g_permErrors = 0;
static long g_filesScanned = 0;

bool tryDictAt(const std::string& path, long offset, const std::vector<uint8_t>& data,
               uint32_t targetDictId, bool& targetHit)
{
    if (offset + 8 > (long)data.size()) return false;

    uint32_t dictId = data[offset + 4] | (data[offset + 5] << 8) |
                      (data[offset + 6] << 16) | (data[offset + 7] << 24);

    if (targetDictId != 0 && dictId != targetDictId) return false;

    // Try increasing dictionary sizes: a formatted dict is magic+id+tables+content
    static const long probes[] = {110 * 1024, 64 * 1024, 32 * 1024, 16 * 1024, 8 * 1024, 4 * 1024, 1024};
    for (long size : probes)
    {
        if (offset + size > (long)data.size()) continue;
        ZSTD_DDict* dd = ZSTD_createDDict(data.data() + offset, size);
        if (dd)
        {
            unsigned verified = ZSTD_getDictID_fromDDict(dd);
            ZSTD_freeDDict(dd);
            if (verified == dictId)
            {
                printf("  FOUND: %s +0x%lx  DictID=%u (loadable, tried size<=%ld)\n",
                       path.c_str(), offset, dictId, size);
                targetHit = (targetDictId != 0 && dictId == targetDictId);
                return true;
            }
        }
    }
    printf("  magic-match: %s +0x%lx  DictID=%u (not loadable as dict)\n",
           path.c_str(), offset, dictId);
    return false;
}

void scanFile(const std::string& path, uint32_t targetDictId, bool& targetHit)
{
    struct stat st;
    if (stat(path.c_str(), &st) != 0) return;
    if (!S_ISREG(st.st_mode)) return;
    if (st.st_size < 8 || st.st_size > 512 * 1024 * 1024) return;

    FILE* f = fopen(path.c_str(), "rb");
    if (!f)
    {
        if (errno == EPERM || errno == EACCES) g_permErrors++;
        return;
    }

    g_filesScanned++;
    std::vector<uint8_t> data(st.st_size);
    size_t nread = fread(data.data(), 1, st.st_size, f);
    fclose(f);
    if (nread < 8) return;

    for (long i = 0; i + 8 <= (long)nread; i++)
    {
        if (data[i] == DICT_MAGIC[0] && data[i + 1] == DICT_MAGIC[1] &&
            data[i + 2] == DICT_MAGIC[2] && data[i + 3] == DICT_MAGIC[3])
        {
            bool hit = false;
            if (tryDictAt(path, i, data, targetDictId, hit) && hit)
            {
                targetHit = true;
                return;
            }
        }
    }
}

void scanDir(const std::string& dir, uint32_t targetDictId, bool& targetHit, int depth)
{
    if (depth > 10 || targetHit) return;

    DIR* d = opendir(dir.c_str());
    if (!d)
    {
        if (errno == EPERM || errno == EACCES)
        {
            fprintf(stderr, "  [PERMISSION DENIED] %s\n", dir.c_str());
            g_permErrors++;
        }
        return;
    }

    struct dirent* entry;
    while ((entry = readdir(d)) != nullptr && !targetHit)
    {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
            continue;

        std::string path = dir + "/" + entry->d_name;
        struct stat st;
        if (lstat(path.c_str(), &st) != 0) continue;

        if (S_ISDIR(st.st_mode))
            scanDir(path, targetDictId, targetHit, depth + 1);
        else
            scanFile(path, targetDictId, targetHit);
    }
    closedir(d);
}

int main(int argc, char** argv)
{
    if (argc < 2)
    {
        fprintf(stderr, "Usage: %s <directory> [target_dict_id]\n", argv[0]);
        fprintf(stderr, "  Scans ALL file content for zstd dict magic (0xEC30A437)\n");
        fprintf(stderr, "  target_dict_id defaults to 5, 0 = any\n");
        return 1;
    }

    std::string dir = argv[1];
    uint32_t targetDictId = (argc > 2) ? (uint32_t)atoi(argv[2]) : 5;

    struct stat dst;
    if (stat(dir.c_str(), &dst) != 0 || !S_ISDIR(dst.st_mode))
    {
        fprintf(stderr, "Not a directory: %s\n", dir.c_str());
        return 1;
    }

    printf("Scanning %s for zstd dictionaries (target DictID=%u)...\n", dir.c_str(), targetDictId);

    bool hit = false;
    scanDir(dir, targetDictId, hit, 0);

    printf("\nScanned %ld files, %d permission errors.\n", g_filesScanned, g_permErrors);
    if (g_permErrors > 0)
    {
        fprintf(stderr, "\nWARNING: %d EPERM/EACCES errors — results may be incomplete!\n", g_permErrors);
        fprintf(stderr, "Grant Full Disk Access: System Settings > Privacy & Security > Full Disk Access\n");
    }
    return hit ? 0 : 2;
}
