// Standalone test for src/fpsgame/bgmapsync.h (BG map auto-sync,
// protocol 289). Adapted from Neo's mapsync standalone test
// (Dec 29): same shape - build a bundle from the real map files,
// prove a stale client hashes differently, parse the server bundle
// back byte-identical, and prove traversal / bad extension /
// off-bundle paths / tampering are rejected.
//
// Build + run from the repo root:
//   g++ -std=gnu++17 -Isrc/fpsgame tests/bgmapsync_test.cpp -o /tmp/bgmapsync_test -lz
//   /tmp/bgmapsync_test
// The header expects game.h/tools types (stream, openfile, uchar,
// uint) and rpg::bgmap; minimal stubs below stand in for them, with
// openfile resolving relative to the current directory.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cassert>
#include <iostream>
typedef unsigned char uchar;
typedef unsigned int uint;
struct stream
{
    typedef long offset;
    virtual ~stream() {}
    virtual void close() = 0;
    virtual bool end() = 0;
    virtual offset tell() { return -1; }
    virtual bool seek(offset, int = SEEK_SET) { return false; }
    virtual offset size() { return 0; }
    virtual size_t read(void *, size_t) { return 0; }
    virtual size_t write(const void *, size_t) { return 0; }
};
struct filestream : stream
{
    FILE *f;
    long sz;
    filestream(FILE *f_) : f(f_) { fseek(f, 0, SEEK_END); sz = ftell(f); fseek(f, 0, SEEK_SET); }
    ~filestream() { fclose(f); }
    void close() {}
    bool end() { return feof(f) != 0; }
    offset size() { return sz; }
    size_t read(void *b, size_t n) { return fread(b, 1, n, f); }
};
stream *openfile(const char *name, const char *mode)
{
    FILE *f = fopen(name, mode);
    return f ? new filestream(f) : NULL;
}
namespace rpg
{
    bool bgmap(const char *m)
    {
        return m && (!strcmp(m, "ctf_twinkeeps_b1") ||
                     !strcmp(m, "koth_riverbend_b1") ||
                     !strcmp(m, "tff_craterbattlefield_b1"));
    }
}
#include "bgmapsync.h"

using namespace bgmapsync;

int main()
{
    const char *maps[3] = { "ctf_twinkeeps_b1", "koth_riverbend_b1", "tff_craterbattlefield_b1" };
    for(int m = 0; m < 3; m++)
    {
        std::vector<bundlefile> files;
        std::string err;
        if(!collect(maps[m], files, err))
        {
            std::cout << maps[m] << " collect FAIL: " << err << "\n";
            return 1;
        }
        long long total = 0;
        for(size_t i = 0; i < files.size(); i++)
        {
            total += (long long)files[i].data.size();
            assert(files[i].present);
            std::cout << "  " << files[i].relpath << " " << files[i].data.size() << "\n";
        }
        uint hash = bundlehash(files);
        std::cout << maps[m] << " files=" << files.size() << " bytes=" << total
                  << " hash=" << std::hex << hash << std::dec << "\n";

        // Round-trip: serialize -> parse -> identical files + hash.
        std::vector<uchar> payload;
        serialize(files, payload);
        std::vector<bundlefile> back;
        assert(parse(&payload[0], (int)payload.size(), maps[m], back, err));
        assert(back.size() == files.size());
        assert(bundlehash(back) == hash);
        for(size_t i = 0; i < files.size(); i++)
        {
            assert(back[i].relpath == files[i].relpath);
            assert(back[i].data == files[i].data);
        }

        // Stale client: same file list, old bytes -> different hash.
        std::vector<bundlefile> stale = files;
        stale[0].data = std::vector<uchar>{ 'O', 'L', 'D' };
        assert(bundlehash(stale) != hash);
        // Missing file -> different hash.
        std::vector<bundlefile> missing = files;
        missing[0].present = false;
        missing[0].data.clear();
        assert(bundlehash(missing) != hash);

        // Tampered payload: parse or hash must reject it.
        std::vector<uchar> bad = payload;
        bad[bad.size() - 1] ^= 0xFF;
        std::vector<bundlefile> got;
        assert(!parse(&bad[0], (int)bad.size(), maps[m], got, err) ||
               bundlehash(got) != hash);
    }

    // Riverbend bundle must carry its external terrain (7 files);
    // Twin Keeps must carry its .nav.
    {
        std::vector<bundlefile> files;
        std::string err;
        assert(collect("koth_riverbend_b1", files, err));
        assert(files.size() == 7);
        assert(collect("ctf_twinkeeps_b1", files, err));
        bool havenav = false;
        for(size_t i = 0; i < files.size(); i++)
            if(files[i].relpath == "packages/base/ctf_twinkeeps_b1.nav") havenav = true;
        assert(havenav);
    }

    // Path validation: traversal / bad extension / absolute / empty
    // basename rejected; the real splat texture path accepted.
    const char *badpaths[] = {
        "packages/../rpg.db", "packages/base/evil.exe", "/etc/passwd",
        "packages//base/x.ogz", "packages/base/.ogz", "data/x.ogz",
        "packages/base/x.ogz ", "packages/base/x.sync"
    };
    for(size_t i = 0; i < sizeof(badpaths) / sizeof(badpaths[0]); i++)
        assert(!validrelpath(badpaths[i]));
    assert(validrelpath("packages/dg/floor_soil&grave3.jpg"));
    assert(validrelpath("packages/base/ctf_twinkeeps_b1.nav"));

    // Off-bundle file in a received bundle rejected by parse(), even
    // with a valid path/extension (write-surface restriction).
    {
        std::vector<bundlefile> files;
        std::string err;
        assert(collect("koth_riverbend_b1", files, err));
        bundlefile extra;
        extra.relpath = "packages/base/rpg_01.ogz";
        extra.present = true;
        extra.data = std::vector<uchar>{ 1, 2, 3 };
        files.push_back(extra);
        std::vector<uchar> payload;
        serialize(files, payload);
        std::vector<bundlefile> got;
        assert(!parse(&payload[0], (int)payload.size(), "koth_riverbend_b1", got, err));
        std::cout << "off-bundle file rejected: " << err << "\n";
    }

    std::cout << "PASS\n";
    return 0;
}
