#include <cstdio>
#include <cstring>
#include <vector>

#include "../src/ifs.h"

int main(int argc, char **argv) {
    if (argc < 3) return 2;
    std::wstring path(argv[1], argv[1] + strlen(argv[1]));
    std::vector<uint8_t> bgra;
    int w = 0, h = 0;
    if (!ifs_image(path, argv[2], bgra, w, h)) {
        std::printf("FAIL: could not read %s from the archive\n", argv[2]);
        return 1;
    }
    if (argc > 3) {
        FILE *f = nullptr;
        if (fopen_s(&f, argv[3], "wb") == 0 && f) {
            fwrite(&w, 4, 1, f);
            fwrite(&h, 4, 1, f);
            fwrite(bgra.data(), 1, bgra.size(), f);
            fclose(f);
        }
    }
    std::vector<uint8_t> entry;
    if (!ifs_read_entry(path, "tex", "texturelist.xml", entry) || entry.size() < 12 || entry[0] != 0xA0) {
        std::printf("FAIL: ifs_read_entry could not read tex/texturelist.xml\n");
        return 1;
    }
    size_t entry_len = entry.size();
    if (ifs_read_entry(path, "tex", "nonexistent_file_xyz.bin", entry)) {
        std::printf("FAIL: ifs_read_entry succeeded on missing entry\n");
        return 1;
    }
    std::printf("ifs: %s is %dx%d (manifest entry %zu bytes)\n", argv[2], w, h, entry_len);
    return 0;
}
