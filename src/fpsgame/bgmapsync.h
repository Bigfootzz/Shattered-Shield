// Battleground map auto-sync (protocol 289, Dec 29, Ed): a client whose
// battleground map files differ from the server's (stale patch, skipped
// intermediate data) is pushed the server's exact map bundle on connect
// and reloads in place, instead of playing a different Riverbend.
//
// Shared client+server bundle definition. Include AFTER game.h and
// rpg/rpg.h (uses stream/openfile from shared/tools and rpg::bgmap).
// Header-only so no build-system change; fpsgame code compiles into
// both the client and the dedicated server.
//
// Bundle for a battleground map = packages/base/<map>.ogz
//   + packages/base/<map>.cfg when present
//   + packages/base/<map>.nav when present (Twin Keeps bot navmesh)
//   + every quoted "packages/..." path on terrainheightfield /
//     terrainsplat lines of that cfg (Riverbend's terrain is external:
//     heightmap + splat textures, so the .ogz alone is not the map).
// Caps: 16 files, 15MiB total. Paths are validated on BOTH sides: the
// server never pushes an arbitrary path and the client never writes
// outside packages/ (extension allowlist .ogz/.cfg/.nav/.png/.jpg),
// and a received bundle may only contain the map's own files plus
// the terrain paths named by the bundle's own cfg.
//
// Wire (N_BG_MAPSYNC, one message both directions, subtype int):
//   c->s subtype 0 (channel 1): mapname string, bundle hash int.
//        Sent after loading a battleground map, next to N_MAPCRC.
//   s->c subtype 1 (channel 2 file packet via sendfile): mapname
//        string, bundle hash int, then the bundle payload:
//        u32le file count; per file u32le path length, path bytes,
//        u32le size, file bytes. Files in sorted relpath order.
// Bundle hash: CRC32 (zlib, same crc32 stream.cpp uses for map crc)
// over each file's relpath + u32le size (0xFFFFFFFF when the file is
// missing locally, so a missing file always mismatches) + contents,
// in sorted relpath order.
#ifndef BGMAPSYNC_H
#define BGMAPSYNC_H

#include <string>
#include <vector>
#include <algorithm>
#include <cstring>
#include <zlib.h>

namespace bgmapsync
{
    static const int MAXFILES = 16;
    static const int MAXTOTAL = 15<<20; // 15MiB (sendfile packet cap is 16MiB)

    struct bundlefile
    {
        std::string relpath;
        std::vector<uchar> data;
        bool present;
        bundlefile() : present(false) {}
    };

    // ^packages/[A-Za-z0-9_./& -]+$ with no "..", no "//", and an
    // allowlisted extension. Anything else is rejected outright.
    static inline bool validrelpath(const char *p)
    {
        if(!p) return false;
        size_t len = strlen(p);
        if(len < 14 || len > 200) return false; // "packages/a.ogz" is 14
        if(strncmp(p, "packages/", 9)) return false;
        if(strstr(p, "..") || strstr(p, "//")) return false;
        if(p[len-1] == '/' || p[len-1] == '.') return false;
        for(size_t i = 0; i < len; i++)
        {
            char c = p[i];
            bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                      (c >= '0' && c <= '9') || c == '_' || c == '.' ||
                      c == '/' || c == '&' || c == ' ' || c == '-';
            if(!ok) return false;
        }
        const char *ext = strrchr(p, '.');
        const char *base = strrchr(p, '/');
        if(!ext || !base || ext <= base + 1) return false; // empty basename
        char lower[8];
        size_t elen = strlen(ext);
        if(elen >= sizeof(lower)) return false;
        for(size_t i = 0; i < elen; i++) lower[i] = (ext[i] >= 'A' && ext[i] <= 'Z') ? ext[i] + 32 : ext[i];
        lower[elen] = '\0';
        return !strcmp(lower, ".ogz") || !strcmp(lower, ".cfg") ||
               !strcmp(lower, ".nav") || !strcmp(lower, ".png") ||
               !strcmp(lower, ".jpg");
    }

    // Read a whole bundle file through the normal game file lookup
    // (homedir shadows install, same as map loading). exists=false
    // when the file is simply not there; false return with
    // exists=true means present but unreadable/oversize.
    static inline bool readwhole(const char *relpath, std::vector<uchar> &out, bool &exists)
    {
        out.clear();
        exists = false;
        stream *f = openfile(relpath, "rb");
        if(!f) return true;
        exists = true;
        stream::offset size = f->size();
        if(size < 0 || size > MAXTOTAL) { delete f; return false; }
        out.resize(size_t(size));
        size_t got = size ? f->read(&out[0], size_t(size)) : 0;
        delete f;
        if(got != size_t(size)) { out.clear(); return false; }
        return true;
    }

    static inline bool addfile(std::vector<bundlefile> &files, const std::string &relpath, std::string &err)
    {
        for(size_t i = 0; i < files.size(); i++)
            if(files[i].relpath == relpath) return true; // dedup
        if(!validrelpath(relpath.c_str()))
        {
            err = "invalid bundle path: " + relpath;
            return false;
        }
        if((int)files.size() >= MAXFILES)
        {
            err = "bundle exceeds 16 files at " + relpath;
            return false;
        }
        bundlefile bf;
        bf.relpath = relpath;
        bool exists = false;
        if(!readwhole(relpath.c_str(), bf.data, exists))
        {
            err = "cannot read bundle file: " + relpath;
            return false;
        }
        bf.present = exists;
        if(!exists) bf.data.clear();
        files.push_back(bf);
        return true;
    }

    // Every quoted "packages/..." path on terrainheightfield /
    // terrainsplat lines of a map cfg. Shared by collect() (local
    // bundle definition) and parse() (received-bundle allowlist).
    static inline std::vector<std::string> terrainpaths(const std::vector<uchar> &cfgdata)
    {
        std::vector<std::string> paths;
        std::string cfg(cfgdata.begin(), cfgdata.end());
        size_t pos = 0;
        while(pos < cfg.size())
        {
            size_t eol = cfg.find('\n', pos);
            if(eol == std::string::npos) eol = cfg.size();
            std::string line = cfg.substr(pos, eol - pos);
            pos = eol + 1;
            size_t start = line.find_first_not_of(" \t\r");
            if(start == std::string::npos) continue;
            line = line.substr(start);
            bool terrain = !line.compare(0, 18, "terrainheightfield") ||
                           !line.compare(0, 12, "terrainsplat");
            if(!terrain) continue;
            // command must be a whole word, not a prefix of another
            size_t cmdlen = !line.compare(0, 18, "terrainheightfield") ? 18 : 12;
            if(line.size() > cmdlen && line[cmdlen] != ' ' && line[cmdlen] != '\t') continue;
            size_t q = 0;
            while((q = line.find('"', q)) != std::string::npos)
            {
                size_t q2 = line.find('"', q + 1);
                if(q2 == std::string::npos) break;
                std::string quoted = line.substr(q + 1, q2 - q - 1);
                q = q2 + 1;
                if(!quoted.compare(0, 9, "packages/")) paths.push_back(quoted);
            }
        }
        return paths;
    }

    // Collect the bundle for a battleground map from local files.
    // Missing files stay in the list with present=false (except the
    // .cfg, which is only in the bundle when present) so the hash
    // mismatches a complete bundle. Sorted by relpath on return.
    static inline bool collect(const char *map, std::vector<bundlefile> &files, std::string &err)
    {
        files.clear();
        err.clear();
        if(!map || !rpg::bgmap(map))
        {
            err = "not a battleground map";
            return false;
        }
        std::string base = std::string("packages/base/") + map;
        if(!addfile(files, base + ".ogz", err)) return false;
        // .nav (bot navmesh) only when present, like the .cfg.
        {
            std::vector<uchar> navdata;
            bool navexists = false;
            if(!readwhole((base + ".nav").c_str(), navdata, navexists))
            {
                err = "cannot read bundle file: " + base + ".nav";
                return false;
            }
            if(navexists && !addfile(files, base + ".nav", err)) return false;
        }

        // .cfg only when present; its terrain lines name the rest.
        std::string cfgrel = base + ".cfg";
        std::vector<uchar> cfgdata;
        bool cfgexists = false;
        if(!readwhole(cfgrel.c_str(), cfgdata, cfgexists))
        {
            err = "cannot read bundle file: " + cfgrel;
            return false;
        }
        if(cfgexists)
        {
            if(!addfile(files, cfgrel, err)) return false;
            std::vector<std::string> terrain = terrainpaths(cfgdata);
            for(size_t i = 0; i < terrain.size(); i++)
                if(!addfile(files, terrain[i], err)) return false;
        }

        std::sort(files.begin(), files.end(),
                  [](const bundlefile &a, const bundlefile &b) { return a.relpath < b.relpath; });
        long long total = 0;
        for(size_t i = 0; i < files.size(); i++)
        {
            total += (long long)files[i].data.size();
            if(total > MAXTOTAL)
            {
                err = "bundle exceeds 15MiB";
                return false;
            }
        }
        return true;
    }

    static inline uint bundlehash(const std::vector<bundlefile> &files)
    {
        uLong crc = crc32(0L, Z_NULL, 0);
        for(size_t i = 0; i < files.size(); i++)
        {
            const bundlefile &bf = files[i];
            crc = crc32(crc, (const Bytef *)bf.relpath.c_str(), (uInt)bf.relpath.size());
            uint size = bf.present ? uint(bf.data.size()) : 0xFFFFFFFFu;
            uchar le[4] = { uchar(size), uchar(size >> 8), uchar(size >> 16), uchar(size >> 24) };
            crc = crc32(crc, le, 4);
            if(bf.present && !bf.data.empty())
                crc = crc32(crc, &bf.data[0], (uInt)bf.data.size());
        }
        return uint(crc);
    }

    static inline bool localhash(const char *map, uint &hash, std::string &err)
    {
        std::vector<bundlefile> files;
        if(!collect(map, files, err)) return false;
        hash = bundlehash(files);
        return true;
    }

    static inline void putu32(std::vector<uchar> &out, uint v)
    {
        out.push_back(uchar(v));
        out.push_back(uchar(v >> 8));
        out.push_back(uchar(v >> 16));
        out.push_back(uchar(v >> 24));
    }

    // Serialize a complete bundle (every file present) for the wire.
    static inline void serialize(const std::vector<bundlefile> &files, std::vector<uchar> &out)
    {
        out.clear();
        putu32(out, uint(files.size()));
        for(size_t i = 0; i < files.size(); i++)
        {
            putu32(out, uint(files[i].relpath.size()));
            out.insert(out.end(), files[i].relpath.begin(), files[i].relpath.end());
            putu32(out, uint(files[i].data.size()));
            out.insert(out.end(), files[i].data.begin(), files[i].data.end());
        }
    }

    // Parse and fully validate a received bundle payload. Nothing is
    // written anywhere by this function; the caller writes only after
    // parse + hash verification both pass.
    static inline bool parse(const uchar *buf, int len, const char *map,
                             std::vector<bundlefile> &files, std::string &err)
    {
        files.clear();
        err.clear();
        if(!buf || len < 4 || !map || !rpg::bgmap(map))
        {
            err = "bad bundle payload";
            return false;
        }
        int pos = 0;
        // bounds-checked u32le reader
        struct reader
        {
            const uchar *buf;
            int len, pos;
            bool u32(uint &v)
            {
                if(pos + 4 > len) return false;
                v = uint(buf[pos]) | (uint(buf[pos+1]) << 8) |
                    (uint(buf[pos+2]) << 16) | (uint(buf[pos+3]) << 24);
                pos += 4;
                return true;
            }
        } r = { buf, len, pos };
        uint count = 0;
        if(!r.u32(count) || count < 1 || count > MAXFILES)
        {
            err = "bad bundle file count";
            return false;
        }
        long long total = 0;
        bool haveogz = false;
        std::string ogzrel = std::string("packages/base/") + map + ".ogz";
        for(uint i = 0; i < count; i++)
        {
            uint pathlen = 0, size = 0;
            if(!r.u32(pathlen) || pathlen < 1 || pathlen > 200 || r.pos + (int)pathlen > r.len)
            {
                err = "bad bundle path length";
                return false;
            }
            std::string relpath((const char *)buf + r.pos, pathlen);
            r.pos += pathlen;
            if(!validrelpath(relpath.c_str()))
            {
                err = "invalid bundle path: " + relpath;
                return false;
            }
            for(size_t j = 0; j < files.size(); j++)
                if(files[j].relpath == relpath)
                {
                    err = "duplicate bundle path: " + relpath;
                    return false;
                }
            if(!r.u32(size) || size > MAXTOTAL || r.pos + (int)size > r.len)
            {
                err = "bad bundle file size: " + relpath;
                return false;
            }
            total += size;
            if(total > MAXTOTAL)
            {
                err = "bundle exceeds 15MiB";
                return false;
            }
            bundlefile bf;
            bf.relpath = relpath;
            bf.present = true;
            bf.data.assign(buf + r.pos, buf + r.pos + size);
            r.pos += size;
            if(relpath == ogzrel) haveogz = true;
            files.push_back(bf);
        }
        if(r.pos != r.len)
        {
            err = "trailing bytes in bundle payload";
            return false;
        }
        if(!haveogz)
        {
            err = "bundle has no map .ogz";
            return false;
        }
        // Restrict the write surface: a bundle may only contain the
        // map's own .ogz/.cfg/.nav plus the terrain paths named by
        // the bundle's own cfg. Anything else is rejected even if
        // the path and extension are individually valid.
        {
            std::string base = std::string("packages/base/") + map;
            std::vector<std::string> allowed;
            allowed.push_back(base + ".ogz");
            allowed.push_back(base + ".cfg");
            allowed.push_back(base + ".nav");
            for(size_t i = 0; i < files.size(); i++)
                if(files[i].relpath == base + ".cfg")
                {
                    std::vector<std::string> terrain = terrainpaths(files[i].data);
                    allowed.insert(allowed.end(), terrain.begin(), terrain.end());
                }
            for(size_t i = 0; i < files.size(); i++)
            {
                bool ok = false;
                for(size_t j = 0; j < allowed.size(); j++)
                    if(files[i].relpath == allowed[j]) { ok = true; break; }
                if(!ok)
                {
                    err = "bundle file not part of map bundle: " + files[i].relpath;
                    return false;
                }
            }
        }
        std::sort(files.begin(), files.end(),
                  [](const bundlefile &a, const bundlefile &b) { return a.relpath < b.relpath; });
        return true;
    }

    // In-memory stream so the server can hand a serialized bundle to
    // sendfile() (which copies the bytes into the packet at once).
    struct memstream : stream
    {
        std::vector<uchar> buf;
        size_t pos;
        memstream(const std::vector<uchar> &data) : buf(data), pos(0) {}
        void close() {}
        bool end() { return pos >= buf.size(); }
        offset tell() { return offset(pos); }
        bool seek(offset p, int whence = SEEK_SET)
        {
            long long np = whence == SEEK_CUR ? (long long)pos + p :
                           whence == SEEK_END ? (long long)buf.size() + p : (long long)p;
            if(np < 0 || np > (long long)buf.size()) return false;
            pos = size_t(np);
            return true;
        }
        offset size() { return offset(buf.size()); }
        size_t read(void *dst, size_t len)
        {
            if(pos + len > buf.size()) len = buf.size() - pos;
            if(len) memcpy(dst, &buf[pos], len);
            pos += len;
            return len;
        }
        size_t write(const void *src, size_t len)
        {
            if(pos + len > buf.size()) buf.resize(pos + len);
            memcpy(&buf[pos], src, len);
            pos += len;
            return len;
        }
    };
}

#endif
