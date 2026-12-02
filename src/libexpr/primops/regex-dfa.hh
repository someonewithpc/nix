#pragma once
///@file

#include <array>
#include <bitset>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <regex>
#include <string>
#include <string_view>
#include <vector>

namespace nix {

/**
 * A byte DFA that decides whether a `std::regex::extended` pattern matches a
 * whole string, as `std::regex_match` does, for a conservative subset of the
 * syntax: printable ASCII, tab, newline and carriage return literals, `\`
 * before a special character, `.`, bracket expressions without
 * backslashes, equivalence classes or collating elements, groups, `|`, `*`,
 * `+`, `?`, `{n}`, `{n,}`, `{n,m}`, and the anchors `^` and `$` where no
 * repeat applies to them. `make` gives null for any other pattern, so the
 * caller keeps using std::regex.
 *
 * What `.` and each bracket expression match is asked of libstdc++ itself,
 * one byte at a time, so the character sets follow its rules (`.` skips NUL,
 * ranges compare plain `char`s, classes use the classic locale).
 */
class RegexDfa
{
    std::array<uint8_t, 256> byteClass{};
    size_t nClasses = 0;
    std::vector<uint32_t> next; // state * nClasses + class
    std::vector<bool> accepting;

    static constexpr uint32_t dead = 0;
    static constexpr uint32_t start = 1;

    using CharSet = std::bitset<256>;

    struct Node
    {
        enum Kind { Set, Concat, Alt, Repeat, Begin, End } kind;
        size_t set = 0;
        std::vector<size_t> children;
        unsigned min = 0, max = 0; // max == unbounded: no limit
    };

    static constexpr unsigned unbounded = ~0u;
    static constexpr unsigned maxBound = 256;
    static constexpr size_t maxNfaStates = 4096;
    static constexpr size_t maxDfaStates = 1024;

    struct Parser
    {
        std::string_view re;
        size_t pos = 0;
        std::vector<Node> nodes;
        std::vector<CharSet> sets;
        int depth = 0;

        static bool isLiteralByte(char c)
        {
            return (c >= 0x20 && c < 0x7f) || c == '\t' || c == '\n' || c == '\r';
        }

        static bool isSpecial(char c)
        {
            return std::string_view(".[]{}()*+?|^$\\").find(c) != std::string_view::npos;
        }

        size_t add(Node n)
        {
            nodes.push_back(std::move(n));
            return nodes.size() - 1;
        }

        size_t addSet(const CharSet & s)
        {
            sets.push_back(s);
            return add({.kind = Node::Set, .set = sets.size() - 1});
        }

        /* The bytes a one-character pattern matches, by libstdc++'s rules.
           Patterns share brackets such as `[[:alnum:]]`, and asking costs
           256 matches, so the answers are kept */
        static std::optional<CharSet> askStdRegex(std::string_view pattern)
        {
            static std::mutex lock;
            static std::map<std::string, std::optional<CharSet>, std::less<>> known;
            std::lock_guard guard(lock);
            if (auto i = known.find(pattern); i != known.end())
                return i->second;
            std::optional<CharSet> res;
            try {
                std::regex r(pattern.data(), pattern.size(), std::regex::extended);
                res.emplace();
                for (int c = 0; c < 256; ++c) {
                    char ch = (char) c;
                    if (std::regex_match(&ch, &ch + 1, r))
                        res->set(c);
                }
            } catch (std::regex_error &) {
                res.reset();
            }
            known.emplace(pattern, res);
            return res;
        }

        std::optional<size_t> bracket()
        {
            auto begin = pos++;
            if (pos < re.size() && re[pos] == '^')
                pos++;
            if (pos < re.size() && re[pos] == ']')
                pos++;
            while (true) {
                if (pos >= re.size())
                    return std::nullopt;
                char c = re[pos];
                if (c == ']')
                    break;
                if (c == '\\' || !isLiteralByte(c))
                    return std::nullopt;
                if (c == '[') {
                    if (pos + 1 >= re.size() || re[pos + 1] != ':')
                        return std::nullopt;
                    auto close = re.find(":]", pos + 2);
                    if (close == std::string_view::npos)
                        return std::nullopt;
                    for (auto i = pos + 2; i < close; ++i)
                        if (re[i] < 'a' || re[i] > 'z')
                            return std::nullopt;
                    pos = close + 2;
                    continue;
                }
                pos++;
            }
            pos++;
            auto s = askStdRegex(re.substr(begin, pos - begin));
            if (!s)
                return std::nullopt;
            return addSet(*s);
        }

        std::optional<unsigned> number()
        {
            unsigned n = 0;
            auto begin = pos;
            while (pos < re.size() && re[pos] >= '0' && re[pos] <= '9') {
                n = n * 10 + (re[pos++] - '0');
                if (n > maxBound)
                    return std::nullopt;
            }
            if (pos == begin)
                return std::nullopt;
            return n;
        }

        std::optional<size_t> atom()
        {
            if (pos >= re.size())
                return std::nullopt;
            char c = re[pos];
            if (!isLiteralByte(c))
                return std::nullopt;
            switch (c) {
            case '^':
                pos++;
                return add({.kind = Node::Begin});
            case '$':
                pos++;
                return add({.kind = Node::End});
            case '(': {
                pos++;
                if (++depth > 64)
                    return std::nullopt;
                auto inner = alternation();
                depth--;
                if (!inner || pos >= re.size() || re[pos] != ')')
                    return std::nullopt;
                pos++;
                return inner;
            }
            case '[':
                return bracket();
            case '.': {
                pos++;
                auto s = askStdRegex(".");
                if (!s)
                    return std::nullopt;
                return addSet(*s);
            }
            case '\\': {
                if (pos + 1 >= re.size() || !isSpecial(re[pos + 1]))
                    return std::nullopt;
                CharSet s;
                s.set((unsigned char) re[pos + 1]);
                pos += 2;
                return addSet(s);
            }
            default: {
                if (isSpecial(c))
                    return std::nullopt;
                CharSet s;
                s.set((unsigned char) c);
                pos++;
                return addSet(s);
            }
            }
        }

        std::optional<size_t> piece()
        {
            auto a = atom();
            if (!a || pos >= re.size())
                return a;
            auto kind = nodes[*a].kind;
            if ((kind == Node::Begin || kind == Node::End)
                && std::string_view("*+?{").find(re[pos]) != std::string_view::npos)
                return std::nullopt;
            unsigned min, max;
            switch (re[pos]) {
            case '*':
                min = 0, max = unbounded, pos++;
                break;
            case '+':
                min = 1, max = unbounded, pos++;
                break;
            case '?':
                min = 0, max = 1, pos++;
                break;
            case '{': {
                pos++;
                auto n = number();
                if (!n || pos >= re.size())
                    return std::nullopt;
                min = max = *n;
                if (re[pos] == ',') {
                    pos++;
                    max = unbounded;
                    if (pos < re.size() && re[pos] != '}') {
                        auto m = number();
                        if (!m || *m < min)
                            return std::nullopt;
                        max = *m;
                    }
                }
                if (pos >= re.size() || re[pos] != '}')
                    return std::nullopt;
                pos++;
                break;
            }
            default:
                return a;
            }
            /* Stacked repeats such as `a**` or `a+?` are left to std::regex */
            if (pos < re.size() && std::string_view("*+?{").find(re[pos]) != std::string_view::npos)
                return std::nullopt;
            return add({.kind = Node::Repeat, .children = {*a}, .min = min, .max = max});
        }

        std::optional<size_t> sequence()
        {
            Node n{.kind = Node::Concat};
            while (pos < re.size() && re[pos] != '|' && re[pos] != ')') {
                auto p = piece();
                if (!p)
                    return std::nullopt;
                n.children.push_back(*p);
            }
            if (n.children.empty())
                return std::nullopt;
            return add(std::move(n));
        }

        std::optional<size_t> alternation()
        {
            Node n{.kind = Node::Alt};
            while (true) {
                auto s = sequence();
                if (!s)
                    return std::nullopt;
                n.children.push_back(*s);
                if (pos < re.size() && re[pos] == '|') {
                    pos++;
                    continue;
                }
                break;
            }
            return add(std::move(n));
        }
    };

    /* Thompson NFA: a state either reads a byte of `set` and goes to `out`,
       or moves to `out` and `out2` without reading */
    struct Nfa
    {
        struct State
        {
            int set; // -1: epsilon, -2: match, -3: at the start, -4: at the end
            uint32_t out = 0, out2 = 0;
        };

        std::vector<State> states;
        const Parser & parser;
        bool tooBig = false;

        uint32_t add(State s)
        {
            if (states.size() >= maxNfaStates)
                tooBig = true;
            states.push_back(s);
            return states.size() - 1;
        }

        /* Builds `node` to continue at `out`, returns its entry */
        uint32_t build(size_t node, uint32_t out)
        {
            if (tooBig)
                return out;
            auto & n = parser.nodes[node];
            switch (n.kind) {
            case Node::Set:
                return add({.set = (int) n.set, .out = out});
            case Node::Begin:
                return add({.set = -3, .out = out});
            case Node::End:
                return add({.set = -4, .out = out});
            case Node::Concat:
                for (auto i = n.children.size(); i-- > 0;)
                    out = build(n.children[i], out);
                return out;
            case Node::Alt: {
                uint32_t entry = build(n.children.back(), out);
                for (auto i = n.children.size() - 1; i-- > 0;)
                    entry = add({.set = -1, .out = build(n.children[i], out), .out2 = entry});
                return entry;
            }
            case Node::Repeat: {
                auto child = n.children[0];
                if (n.max == unbounded) {
                    /* loop: either one more child, coming back here, or out */
                    auto loop = add({.set = -1, .out2 = out});
                    states[loop].out = build(child, loop);
                    out = loop;
                } else
                    for (auto i = n.min; i < n.max; ++i)
                        out = add({.set = -1, .out = build(child, out), .out2 = out});
                for (auto i = 0u; i < n.min; ++i)
                    out = build(child, out);
                return out;
            }
            }
            return out;
        }
    };

public:
    static std::unique_ptr<RegexDfa> make(std::string_view re)
    {
        Parser parser{.re = re};
        auto root = parser.alternation();
        if (!root || parser.pos != re.size())
            return nullptr;

        Nfa nfa{.parser = parser};
        auto matchState = nfa.add({.set = -2});
        auto entry = nfa.build(*root, matchState);
        if (nfa.tooBig)
            return nullptr;

        auto dfa = std::make_unique<RegexDfa>();

        /* Bytes that every set treats alike share a class */
        std::map<std::vector<bool>, uint8_t> signatures;
        for (int c = 0; c < 256; ++c) {
            std::vector<bool> sig;
            for (auto & s : parser.sets)
                sig.push_back(s.test(c));
            auto [it, inserted] = signatures.try_emplace(sig, signatures.size());
            dfa->byteClass[c] = it->second;
        }
        dfa->nClasses = signatures.size();
        std::vector<uint8_t> classRep(dfa->nClasses);
        for (int c = 255; c >= 0; --c)
            classRep[dfa->byteClass[c]] = c;

        /* The states reachable without reading. `^` passes only before the
           first byte; `$` stays in the set and passes only at the end */
        auto closure = [&](std::vector<uint32_t> from, bool atStart) {
            std::vector<bool> seen(nfa.states.size());
            std::vector<uint32_t> res;
            while (!from.empty()) {
                auto s = from.back();
                from.pop_back();
                if (seen[s])
                    continue;
                seen[s] = true;
                auto kind = nfa.states[s].set;
                if (kind == -1) {
                    from.push_back(nfa.states[s].out2);
                    from.push_back(nfa.states[s].out);
                } else if (kind == -3) {
                    if (atStart)
                        from.push_back(nfa.states[s].out);
                } else
                    res.push_back(s);
            }
            std::sort(res.begin(), res.end());
            return res;
        };

        /* The start state stays apart from any later state with the same
           NFA states, since `^` passes only there */
        using Key = std::pair<std::vector<uint32_t>, bool>;
        std::map<Key, uint32_t> ids;
        std::vector<Key> todo;
        auto id = [&](std::vector<uint32_t> set, bool atStart) -> std::optional<uint32_t> {
            if (set.empty())
                return dead;
            Key key{std::move(set), atStart};
            auto [it, inserted] = ids.try_emplace(key, ids.size() + 1);
            if (inserted) {
                if (ids.size() + 1 > maxDfaStates)
                    return std::nullopt;
                todo.push_back(std::move(key));
            }
            return it->second;
        };

        dfa->next.assign(dfa->nClasses, dead);
        dfa->accepting.push_back(false);
        if (!id(closure({entry}, true), true))
            return nullptr;
        for (size_t done = 0; done < todo.size(); ++done) {
            auto [set, atStart] = todo[done];
            dfa->next.resize(dfa->next.size() + dfa->nClasses, dead);
            /* At the end, `$` passes too; `^` still passes on an empty
               string, which only the start state sees */
            bool accepts = false;
            {
                std::vector<uint32_t> from(set.begin(), set.end());
                std::vector<bool> seen(nfa.states.size());
                while (!from.empty() && !accepts) {
                    auto s = from.back();
                    from.pop_back();
                    if (seen[s])
                        continue;
                    seen[s] = true;
                    auto & st = nfa.states[s];
                    if (st.set == -2)
                        accepts = true;
                    else if (st.set == -1) {
                        from.push_back(st.out);
                        from.push_back(st.out2);
                    } else if (st.set == -4 || (st.set == -3 && atStart))
                        from.push_back(st.out);
                }
            }
            dfa->accepting.push_back(accepts);
            for (size_t cls = 0; cls < dfa->nClasses; ++cls) {
                std::vector<uint32_t> targets;
                for (auto s : set)
                    if (nfa.states[s].set >= 0 && parser.sets[nfa.states[s].set].test(classRep[cls]))
                        targets.push_back(nfa.states[s].out);
                auto t = id(closure(std::move(targets), false), false);
                if (!t)
                    return nullptr;
                dfa->next[(done + 1) * dfa->nClasses + cls] = *t;
            }
        }
        return dfa;
    }

    bool matches(std::string_view s) const
    {
        uint32_t state = start;
        for (unsigned char c : s) {
            state = next[state * nClasses + byteClass[c]];
            if (state == dead)
                return false;
        }
        return accepting[state];
    }
};

} // namespace nix
