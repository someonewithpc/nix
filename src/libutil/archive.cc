#include <algorithm>
#include <bit>
#include <cerrno>
#include <cstring>
#include <limits>
#include <map>

#include <strings.h> // for strcasecmp

#include "nix/util/archive.hh"
#include "nix/util/config-global.hh"
#include "nix/util/source-accessor.hh"
#include "nix/util/source-path.hh"
#include "nix/util/file-system.hh"
#include "nix/util/signals.hh"

namespace nix {

struct ArchiveSettings : Config
{
private:
    void anchor() override;
public:

    Setting<bool> useCaseHack{
        this,
#ifdef __APPLE__
        true,
#else
        false,
#endif
        "use-case-hack",
        "Whether to enable a macOS-specific hack for dealing with file name case collisions."};
};

static ArchiveSettings archiveSettings;

static GlobalConfig::Register rArchiveSettings(&archiveSettings);

/* Maximum directory nesting depth for dumpPath()/parseDump(). Bounds
   stack usage so deep trees cannot overflow the (possibly coroutine)
   stack these run on. */
static constexpr size_t narMaxDepth = 64;

PathFilter defaultPathFilter = [](const std::string &) { return true; };

namespace {

/**
 * Gathers the NAR framing (tags, lengths, names, link targets and
 * padding) and hands it to the sink in one call, instead of three
 * sink calls for each string. The bytes and their order are those of
 * `operator<<`; whatever was gathered reaches the sink before any
 * file contents and before an exception leaves the dump.
 */
struct NarFramer
{
    Sink & sink;
    std::string buf;
    size_t len = 0;

    static constexpr size_t flushAt = 4096;

    char * grow(size_t n)
    {
        if (len + n > buf.size())
            buf.resize(std::max(buf.size() * 2, len + n + flushAt));
        auto p = buf.data() + len;
        len += n;
        return p;
    }

    static void putNum(char * p, uint64_t n)
    {
        if constexpr (std::endian::native == std::endian::little)
            memcpy(p, &n, 8);
        else
            for (int i = 0; i < 8; ++i)
                p[i] = (char) ((n >> (8 * i)) & 0xff);
    }

    void num(uint64_t n)
    {
        putNum(grow(8), n);
    }

    void padding(uint64_t size)
    {
        if (size % 8)
            memset(grow(8 - size % 8), 0, 8 - size % 8);
    }

    NarFramer & operator<<(std::string_view s)
    {
        size_t padded = (s.size() + 7) & ~(size_t) 7;
        auto p = grow(8 + padded);
        putNum(p, s.size());
        if (padded)
            memset(p + padded, 0, 8);
        memcpy(p + 8, s.data(), s.size());
        return *this;
    }

    void flush()
    {
        if (!len)
            return;
        auto n = len;
        len = 0;
        sink({buf.data(), n});
    }

    void maybeFlush()
    {
        if (len >= flushAt)
            flush();
    }
};

} // namespace

/**
 * Without `withContents`, regular files are left out, but the filter
 * sees the same paths in the same order.
 */
static void dumpPathImpl(
    SourceAccessor & self, const CanonPath & path, Sink & sink, PathFilter & filter, bool withContents)
{
    using enum SourceAccessor::Type;
    using Stat = SourceAccessor::Stat;
    using DirEntry = SourceAccessor::DirEntry;

    NarFramer frame{sink};

    auto dumpContents = [&frame, withContents](SourceAccessor & accessor, const CanonPath & path) {
        if (!withContents)
            return;
        frame << "contents";
        std::optional<uint64_t> size;
        accessor.readFile(path, frame.sink, [&](uint64_t _size) {
            size = _size;
            frame.num(_size);
            frame.flush();
        });
        assert(size);
        frame.padding(*size);
    };

    frame << narVersionMagic1;

    auto dump = [&frame, &filter, &dumpContents](
        this const auto & dump,
        SourceAccessor & accessor,
        const CanonPath & path,
        const CanonPath & filterPath,
        size_t depth,
        DirEntry knownType) -> void {
        checkInterrupt();

        if (depth >= narMaxDepth)
            throw Error("path '%s' exceeds maximum NAR directory depth of %d", accessor.showPath(path), narMaxDepth);

        Stat st;
        if (knownType == tSymlink || knownType == tDirectory)
            st.type = *knownType;
        else
            st = accessor.lstat(path);

        frame << "(";

        if (st.type == tRegular) {
            frame << "type" << "regular";
            if (st.isExecutable)
                frame << "executable" << "";
            dumpContents(accessor, path);
        }

        else if (st.type == tDirectory) {
            frame << "type" << "directory";

            /* If we're on a case-insensitive system like macOS, undo
               the case hack applied by restorePath(). */
            auto entries = accessor.readDirectory(path);
            bool useCaseHack = archiveSettings.useCaseHack;
            StringMap unhacked;
            if (useCaseHack)
                for (auto & i : entries) {
                    std::string name(i.first);
                    size_t pos = i.first.find(caseHackSuffix);
                    if (pos != std::string::npos) {
                        debug("removing case hack suffix from '%s'", path / i.first);
                        name.erase(pos);
                    }
                    if (!unhacked.emplace(name, i.first).second)
                        throw Error(
                            "file name collision between '%s' and '%s'", (path / unhacked[name]), (path / i.first));
                }

            accessor.readDirectory(path, [&](SourceAccessor & subdirAccessor, const CanonPath & subdirRelPath) {
                bool typesExact = accessor.direntTypesMatchLstat() && subdirAccessor.direntTypesMatchLstat();
                CanonPath entryPath = subdirRelPath;
                CanonPath entryFilterPath = filterPath;
                auto dumpEntry = [&](const std::string & name, const std::string & onDisk, DirEntry type) {
                    entryFilterPath.push(name);
                    if (filter(entryFilterPath.abs())) {
                        frame << "entry" << "(" << "name" << name << "node";
                        if (name != onDisk) {
                            entryFilterPath.pop();
                            entryFilterPath.push(onDisk);
                        }
                        entryPath.push(onDisk);
                        dump(subdirAccessor, entryPath, entryFilterPath, depth + 1, typesExact ? type : std::nullopt);
                        entryPath.pop();
                        frame << ")";
                        frame.maybeFlush();
                    }
                    entryFilterPath.pop();
                };
                if (useCaseHack)
                    for (auto & i : unhacked)
                        dumpEntry(i.first, i.second, std::nullopt);
                else
                    /* Without the case hack, the names map to themselves in the same order. */
                    for (auto & i : entries)
                        dumpEntry(i.first, i.first, i.second);
            });
        }

        else if (st.type == tSymlink)
            frame << "type" << "symlink" << "target" << accessor.readLink(path);

        else
            throw Error("file '%s' has an unsupported type", path);

        frame << ")";
    };

    try {
        dump(self, path, path, 0, std::nullopt);
    } catch (...) {
        frame.flush();
        throw;
    }

    frame.flush();
}

void SourceAccessor::dumpPath(const CanonPath & path, Sink & sink, PathFilter & filter)
{
    dumpPathImpl(*this, path, sink, filter, true);
}

void SourceAccessor::walkFiltered(const CanonPath & path, PathFilter & filter)
{
    NullSink sink;
    dumpPathImpl(*this, path, sink, filter, false);
}

void ArchiveSettings::anchor() {}

time_t dumpPathAndGetMtime(const std::filesystem::path & path, Sink & sink, PathFilter & filter)
{
    SourcePath path2 = makeFSSourceAccessor(absPath(path), /*trackLastModified=*/true);
    path2.dumpPath(sink, filter);
    return path2.accessor->getLastModified().value();
}

void dumpPath(const std::filesystem::path & path, Sink & sink, PathFilter & filter)
{
    SourcePath path2 = makeFSSourceAccessor(absPath(path), /*trackLastModified=*/false);
    path2.dumpPath(sink, filter);
}

void dumpString(std::string_view s, Sink & sink)
{
    sink << narVersionMagic1 << "(" << "type" << "regular" << "contents" << s << ")";
}

template<typename... Args>
static SerialisationError badArchive(std::string_view s, Args &&... args)
{
    return SerialisationError("bad archive: " + s, std::forward<Args>(args)...);
}

static void parseContents(CreateRegularFileSink & sink, Source & source)
{
    uint64_t size = readLongLong(source);

    sink.preallocateContents(size);

    if (sink.skipContents) {
        uint64_t left = size;
        /* Source::skip takes a size_t, which might be narrower on 32 bit systems, so
           be careful around truncations. */
        while (left) {
            size_t toSkip = std::min<uint64_t>(left, std::numeric_limits<size_t>::max());
            source.skip(toSkip);
            left -= toSkip;
        }
    } else {
        source.drainInto(sink, size);
    }

    readPadding(size, source);
}

struct CaseInsensitiveCompare
{
    bool operator()(const std::string & a, const std::string & b) const
    {
        return strcasecmp(a.c_str(), b.c_str()) < 0;
    }
};

static void parse(FileSystemObjectSink & sink, Source & source, const CanonPath & path, size_t depth)
{
    if (depth >= narMaxDepth)
        throw badArchive("NAR directory nesting exceeds maximum depth of %d", narMaxDepth);

    /* NAR keywords are all <= 10 bytes; a little slack keeps error
       messages useful for short garbage without allowing large
       allocations. */
    constexpr size_t narMaxTag = 32;
    /* Format-defined bounds, intentionally independent of host
       NAME_MAX/PATH_MAX. */
    constexpr size_t narMaxName = 255;
    constexpr size_t narMaxTarget = 4095;

    auto getString = [&](size_t max) {
        checkInterrupt();
        return readString(source, max);
    };

    auto expectTag = [&](std::string_view expected) {
        auto tag = getString(narMaxTag);
        if (tag != expected)
            throw badArchive("expected tag '%s', got '%s'", expected, tag);
    };

    expectTag("(");

    expectTag("type");

    auto type = getString(narMaxTag);

    if (type == "regular") {
        sink.createRegularFile(path, [&](auto & crf) {
            auto tag = getString(narMaxTag);

            if (tag == "executable") {
                auto s2 = getString(0);
                if (s2 != "")
                    throw badArchive("executable marker has non-empty value");
                crf.isExecutable();
                tag = getString(narMaxTag);
            }

            if (tag != "contents")
                throw badArchive("expected tag 'contents', got '%s'", tag);

            parseContents(crf, source);

            expectTag(")");
        });
    }

    else if (type == "directory") {
        sink.createDirectory(path, [&](FileSystemObjectSink & dirSink, const CanonPath & relDirPath) {
            std::map<std::string, int, CaseInsensitiveCompare> names;

            std::string prevName;

            while (1) {
                auto tag = getString(narMaxTag);

                if (tag == ")")
                    break;

                if (tag != "entry")
                    throw badArchive("expected tag 'entry' or ')', got '%s'", tag);

                expectTag("(");

                expectTag("name");

                auto name = getString(narMaxName);
                if (name.empty() || name == "." || name == ".." || name.find('/') != std::string::npos
                    || name.find((char) 0) != std::string::npos)
                    throw badArchive("NAR contains invalid file name '%1%'", name);
                if (name <= prevName)
                    throw badArchive("NAR directory is not sorted");
                prevName = name;
                if (archiveSettings.useCaseHack) {
                    auto i = names.find(name);
                    if (i != names.end()) {
                        debug("case collision between '%1%' and '%2%'", i->first, name);
                        name += caseHackSuffix;
                        name += std::to_string(++i->second);
                        auto j = names.find(name);
                        if (j != names.end())
                            throw badArchive(
                                "NAR contains file name '%s' that collides with case-hacked file name '%s'",
                                prevName,
                                j->first);
                    } else
                        names[name] = 0;
                }

                expectTag("node");

                parse(dirSink, source, relDirPath / name, depth + 1);

                expectTag(")");
            }
        });
    }

    else if (type == "symlink") {
        expectTag("target");

        auto target = getString(narMaxTarget);
        if (target.empty() || target.find((char) 0) != std::string::npos)
            throw badArchive("NAR contains invalid symlink target");
        sink.createSymlink(path, target);

        expectTag(")");
    }

    else
        throw badArchive("unknown file type '%s'", type);
}

void parseDump(FileSystemObjectSink & sink, Source & source)
{
    std::string version;
    try {
        version = readString(source, narVersionMagic1.size());
    } catch (SerialisationError & e) {
        /* This generally means the integer at the start couldn't be
           decoded.  Ignore and throw the exception below. */
    }
    if (version != narVersionMagic1)
        throw badArchive("input doesn't look like a Nix archive");
    parse(sink, source, CanonPath::root, 0);
}

void restorePath(const std::filesystem::path & path, Source & source, bool startFsync, RestoreSinkHooks * hooks)
{
    RestoreSink sink{startFsync, hooks};
    sink.dstPath = path;
    parseDump(sink, source);
}

void copyNAR(Source & source, Sink & sink)
{
    // FIXME: if 'source' is the output of dumpPath() followed by EOF,
    // we should just forward all data directly without parsing.

    NullFileSystemObjectSink parseSink; /* just parse the NAR */

    TeeSource wrapper{source, sink};

    parseDump(parseSink, wrapper);
}

} // namespace nix
