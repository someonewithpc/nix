#pragma once
///@file

#include <optional>
#include <string_view>

#include <toml.hpp>

namespace nix {

/**
 * Parses the plain subset of TOML that `Cargo.lock` files and simple
 * manifests use into the tree `toml::parse` builds for them, inserting the
 * keys of every table in the same order, so the tables iterate in the same
 * order too.
 *
 * The subset: printable ASCII, comments, `[name]` and `[[name]]` headers
 * with bare names, bare keys, strings without escapes, decimal integers
 * that fit, booleans, and arrays of those. Anything else, valid TOML or not,
 * gives `std::nullopt`, and the caller hands the text to toml11, so errors
 * stay toml11's.
 */
class SimpleTomlParser
{
    const char * p;
    const char * const end;

    static constexpr int maxDepth = 32;

    static bool isPrintable(char c)
    {
        return c >= 0x20 && c <= 0x7e;
    }

    void skipWs()
    {
        while (p < end && (*p == ' ' || *p == '\t'))
            ++p;
    }

    bool skipComment()
    {
        if (p == end || *p != '#')
            return true;
        for (++p; p < end && *p != '\n' && *p != '\r'; ++p)
            if (!isPrintable(*p) && *p != '\t')
                return false;
        return true;
    }

    bool newline()
    {
        if (p == end)
            return true;
        if (*p == '\n') {
            ++p;
            return true;
        }
        if (*p == '\r' && p + 1 < end && p[1] == '\n') {
            p += 2;
            return true;
        }
        return false;
    }

    bool endOfLine()
    {
        skipWs();
        return skipComment() && newline();
    }

    std::optional<std::string_view> bareKey()
    {
        auto start = p;
        while (p < end
               && ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '_'
                   || *p == '-'))
            ++p;
        if (p == start)
            return std::nullopt;
        return std::string_view(start, p);
    }

    std::optional<toml::value> string(char quote)
    {
        /* `""` is an empty string, `"""` opens a multi-line one */
        if (end - p >= 3 && p[1] == quote && p[2] == quote)
            return std::nullopt;
        auto start = ++p;
        while (p < end && *p != quote) {
            if (!isPrintable(*p) || *p == '\\')
                return std::nullopt;
            ++p;
        }
        if (p == end)
            return std::nullopt;
        std::string s(start, p++);
        return toml::value(std::move(s));
    }

    std::optional<toml::value> integer()
    {
        auto start = p;
        while (p < end && *p >= '0' && *p <= '9')
            ++p;
        auto digits = p - start;
        if ((digits > 1 && *start == '0') || digits > 18)
            return std::nullopt;
        std::int64_t n = 0;
        for (auto q = start; q < p; ++q)
            n = n * 10 + (*q - '0');
        return toml::value(n);
    }

    std::optional<toml::value> keyword(std::string_view word, bool b)
    {
        if (std::string_view(p, end).substr(0, word.size()) != word)
            return std::nullopt;
        p += word.size();
        return toml::value(b);
    }

    /* Whitespace, newlines and comments between array elements */
    bool skipArraySpace()
    {
        while (true) {
            skipWs();
            if (!skipComment())
                return false;
            if (p == end)
                return true;
            if (*p != '\n' && *p != '\r')
                return true;
            if (!newline())
                return false;
        }
    }

    std::optional<toml::value> array(int depth)
    {
        ++p;
        toml::array elems;
        while (true) {
            if (!skipArraySpace())
                return std::nullopt;
            if (p < end && *p == ']')
                break;
            auto elem = value(depth + 1);
            if (!elem)
                return std::nullopt;
            elems.push_back(std::move(*elem));
            if (!skipArraySpace())
                return std::nullopt;
            if (p < end && *p == ',') {
                ++p;
                continue;
            }
            if (p < end && *p == ']')
                break;
            return std::nullopt;
        }
        ++p;
        return toml::value(std::move(elems));
    }

    /* A value ends where the next delimiter must follow; text such as
       `1.5`, `1979-05-27` or `truex` then fails the caller's check for that
       delimiter */
    std::optional<toml::value> value(int depth)
    {
        if (p == end || depth > maxDepth)
            return std::nullopt;
        switch (*p) {
        case '"':
        case '\'':
            return string(*p);
        case '[':
            return array(depth);
        case 't':
            return keyword("true", true);
        case 'f':
            return keyword("false", false);
        default:
            if (*p >= '0' && *p <= '9')
                return integer();
            return std::nullopt;
        }
    }

    /* `[name]` or `[[name]]`, with the brackets already checked */
    std::optional<std::string_view> header(bool arrayOfTables)
    {
        p += arrayOfTables ? 2 : 1;
        skipWs();
        auto name = bareKey();
        if (!name)
            return std::nullopt;
        skipWs();
        for (int i = arrayOfTables ? 2 : 1; i > 0; --i) {
            if (p == end || *p != ']')
                return std::nullopt;
            ++p;
        }
        if (!endOfLine())
            return std::nullopt;
        return name;
    }

public:
    SimpleTomlParser(std::string_view s)
        : p(s.data())
        , end(s.data() + s.size())
    {
    }

    std::optional<toml::value> parse()
    {
        toml::value root(toml::table{});
        auto * table = &root.as_table();
        /* The root keys toml11 would reject reopening: every header name
           except those of arrays of tables, which `[[name]]` appends to */
        std::vector<std::string_view> arraysOfTables;

        while (true) {
            skipWs();
            if (!skipComment())
                return std::nullopt;
            if (p == end)
                break;
            if (*p == '\n' || *p == '\r') {
                if (!newline())
                    return std::nullopt;
                continue;
            }

            if (*p == '[') {
                bool isArray = p + 1 < end && p[1] == '[';
                auto name = header(isArray);
                if (!name)
                    return std::nullopt;
                auto & rootTable = root.as_table();
                auto found = rootTable.find(std::string(*name));
                if (!isArray) {
                    if (found != rootTable.end())
                        return std::nullopt;
                    rootTable.emplace(std::string(*name), toml::value(toml::table{}));
                    table = &rootTable.at(std::string(*name)).as_table();
                } else if (found == rootTable.end()) {
                    rootTable.emplace(std::string(*name), toml::value(toml::array{toml::value(toml::table{})}));
                    arraysOfTables.push_back(*name);
                    table = &rootTable.at(std::string(*name)).as_array().back().as_table();
                } else {
                    if (std::ranges::find(arraysOfTables, *name) == arraysOfTables.end())
                        return std::nullopt;
                    auto & elems = found->second.as_array();
                    elems.push_back(toml::value(toml::table{}));
                    table = &elems.back().as_table();
                }
                continue;
            }

            auto key = bareKey();
            if (!key)
                return std::nullopt;
            skipWs();
            if (p == end || *p != '=')
                return std::nullopt;
            ++p;
            skipWs();
            auto v = value(0);
            if (!v || !endOfLine())
                return std::nullopt;
            std::string k(*key);
            if (table->contains(k))
                return std::nullopt;
            table->emplace(std::move(k), std::move(*v));
        }

        return root;
    }
};

} // namespace nix
