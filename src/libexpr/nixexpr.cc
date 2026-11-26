#include "nix/expr/nixexpr.hh"
#include "nix/expr/eval.hh"
#include "nix/expr/symbol-table.hh"
#include "nix/util/util.hh"
#include "nix/expr/print.hh"

#include <cstdlib>
#include <deque>
#include <sstream>

#include "nix/util/strings-inline.hh"

namespace nix {

Counter Expr::nrExprs;

ExprBlackHole eBlackHole;

// FIXME: remove, because *symbols* are abstract and do not have a single
//        textual representation; see printIdentifier()
std::ostream & operator<<(std::ostream & str, const SymbolStr & symbol)
{
    std::string_view s = symbol;
    return printIdentifier(str, s);
}

void Expr::show(const SymbolTable & symbols, std::ostream & str) const
{
    unreachable();
}

void ExprInt::show(const SymbolTable & symbols, std::ostream & str) const
{
    str << v.integer();
}

void ExprFloat::show(const SymbolTable & symbols, std::ostream & str) const
{
    str << v.fpoint();
}

void ExprString::show(const SymbolTable & symbols, std::ostream & str) const
{
    printLiteralString(str, v.string_view());
}

void ExprPath::show(const SymbolTable & symbols, std::ostream & str) const
{
    str << v.pathStrView();
}

void ExprVar::show(const SymbolTable & symbols, std::ostream & str) const
{
    str << symbols[name];
}

void ExprSelect::show(const SymbolTable & symbols, std::ostream & str) const
{
    str << "(";
    e->show(symbols, str);
    str << ")." << showAttrSelectionPath(symbols, getAttrPath());
    if (def) {
        str << " or (";
        def->show(symbols, str);
        str << ")";
    }
}

void ExprOpHasAttr::show(const SymbolTable & symbols, std::ostream & str) const
{
    str << "((";
    e->show(symbols, str);
    str << ") ? " << showAttrSelectionPath(symbols, attrPath) << ")";
}

void ExprAttrs::showBindings(const SymbolTable & symbols, std::ostream & str) const
{
    typedef const AttrDefs::value_type * Attr;
    std::vector<Attr> sorted;
    for (auto & i : *attrs)
        sorted.push_back(&i);
    std::sort(sorted.begin(), sorted.end(), [&](Attr a, Attr b) {
        std::string_view sa = symbols[a->first], sb = symbols[b->first];
        return sa < sb;
    });
    std::vector<Symbol> inherits;
    // We can use the displacement as a proxy for the order in which the symbols were parsed.
    // The assignment of displacements should be deterministic, so that showBindings is deterministic.
    std::map<Displacement, std::vector<Symbol>> inheritsFrom;
    for (auto & i : sorted) {
        switch (i->second.kind) {
        case AttrDef::Kind::Plain:
            break;
        case AttrDef::Kind::Inherited:
            inherits.push_back(i->first);
            break;
        case AttrDef::Kind::InheritedFrom: {
            auto & select = dynamic_cast<ExprSelect &>(*i->second.e);
            auto & from = dynamic_cast<ExprInheritFrom &>(*select.e);
            inheritsFrom[from.displ].push_back(i->first);
            break;
        }
        }
    }
    if (!inherits.empty()) {
        str << "inherit";
        for (auto sym : inherits)
            str << " " << symbols[sym];
        str << "; ";
    }
    for (const auto & [from, syms] : inheritsFrom) {
        str << "inherit (";
        (*inheritFromExprs)[from]->show(symbols, str);
        str << ")";
        for (auto sym : syms)
            str << " " << symbols[sym];
        str << "; ";
    }
    for (auto & i : sorted) {
        if (i->second.kind == AttrDef::Kind::Plain) {
            str << symbols[i->first] << " = ";
            i->second.e->show(symbols, str);
            str << "; ";
        }
    }
    for (auto & i : *dynamicAttrs) {
        str << "\"${";
        i.nameExpr->show(symbols, str);
        str << "}\" = ";
        i.valueExpr->show(symbols, str);
        str << "; ";
    }
}

void ExprAttrs::show(const SymbolTable & symbols, std::ostream & str) const
{
    if (recursive)
        str << "rec ";
    str << "{ ";
    showBindings(symbols, str);
    str << "}";
}

void ExprList::show(const SymbolTable & symbols, std::ostream & str) const
{
    str << "[ ";
    for (auto & i : elems) {
        str << "(";
        i->show(symbols, str);
        str << ") ";
    }
    str << "]";
}

void ExprLambda::show(const SymbolTable & symbols, std::ostream & str) const
{
    str << "(";
    if (auto formals = getFormals()) {
        str << "{ ";
        bool first = true;
        // the natural Symbol ordering is by creation time, which can lead to the
        // same expression being printed in two different ways depending on its
        // context. always use lexicographic ordering to avoid this.
        for (auto & i : formals->lexicographicOrder(symbols)) {
            if (first)
                first = false;
            else
                str << ", ";
            str << symbols[i.name];
            if (i.def) {
                str << " ? ";
                i.def->show(symbols, str);
            }
        }
        if (ellipsis) {
            if (!first)
                str << ", ";
            str << "...";
        }
        str << " }";
        if (arg)
            str << " @ ";
    }
    if (arg)
        str << symbols[arg];
    str << ": ";
    body->show(symbols, str);
    str << ")";
}

void ExprCall::show(const SymbolTable & symbols, std::ostream & str) const
{
    str << '(';
    fun->show(symbols, str);
    for (auto e : *args) {
        str << ' ';
        e->show(symbols, str);
    }
    str << ')';
}

void ExprLet::show(const SymbolTable & symbols, std::ostream & str) const
{
    str << "(let ";
    attrs->showBindings(symbols, str);
    str << "in ";
    body->show(symbols, str);
    str << ")";
}

void ExprWith::show(const SymbolTable & symbols, std::ostream & str) const
{
    str << "(with ";
    attrs->show(symbols, str);
    str << "; ";
    body->show(symbols, str);
    str << ")";
}

void ExprIf::show(const SymbolTable & symbols, std::ostream & str) const
{
    str << "(if ";
    cond->show(symbols, str);
    str << " then ";
    then->show(symbols, str);
    str << " else ";
    else_->show(symbols, str);
    str << ")";
}

void ExprAssert::show(const SymbolTable & symbols, std::ostream & str) const
{
    str << "assert ";
    cond->show(symbols, str);
    str << "; ";
    body->show(symbols, str);
}

void ExprOpNot::show(const SymbolTable & symbols, std::ostream & str) const
{
    str << "(! ";
    e->show(symbols, str);
    str << ")";
}

void ExprConcatStrings::show(const SymbolTable & symbols, std::ostream & str) const
{
    bool first = true;
    str << "(";
    for (auto & i : es) {
        if (first)
            first = false;
        else
            str << " + ";
        i.second->show(symbols, str);
    }
    str << ")";
}

void ExprPos::show(const SymbolTable & symbols, std::ostream & str) const
{
    str << "__curPos";
}

std::string showAttrSelectionPath(const SymbolTable & symbols, std::span<const AttrName> attrPath)
{
    std::ostringstream out;
    bool first = true;
    for (auto & i : attrPath) {
        if (!first)
            out << '.';
        else
            first = false;
        if (i.symbol)
            out << symbols[i.symbol];
        else {
            out << "\"${";
            i.expr->show(symbols, out);
            out << "}\"";
        }
    }
    return out.str();
}

/* Computing levels/displacements for variables. */

void Expr::bindVars(EvalState & es, const std::shared_ptr<const StaticEnv> & env)
{
    unreachable();
}

void ExprInt::bindVars(EvalState & es, const std::shared_ptr<const StaticEnv> & env)
{
    if (es.debugRepl)
        es.exprEnvs.insert(std::make_pair(this, env));
}

void ExprFloat::bindVars(EvalState & es, const std::shared_ptr<const StaticEnv> & env)
{
    if (es.debugRepl)
        es.exprEnvs.insert(std::make_pair(this, env));
}

void ExprString::bindVars(EvalState & es, const std::shared_ptr<const StaticEnv> & env)
{
    if (es.debugRepl)
        es.exprEnvs.insert(std::make_pair(this, env));
}

void ExprPath::bindVars(EvalState & es, const std::shared_ptr<const StaticEnv> & env)
{
    if (es.debugRepl)
        es.exprEnvs.insert(std::make_pair(this, env));
}

void ExprVar::bindVars(EvalState & es, const std::shared_ptr<const StaticEnv> & env)
{
    if (es.debugRepl)
        es.exprEnvs.insert(std::make_pair(this, env));

    fromWith = nullptr;

    /* Check whether the variable appears in the environment.  If so,
       set its level and displacement. */
    const StaticEnv * curEnv;
    Level level;
    int withLevel = -1;
    for (curEnv = env.get(), level = 0; curEnv; curEnv = curEnv->up.get(), level++) {
        if (curEnv->isWith) {
            if (withLevel == -1)
                withLevel = level;
        } else {
            auto i = curEnv->find(name);
            if (i != curEnv->vars.end()) {
                this->level = level;
                displ = i->second;
                return;
            }
        }
    }

    /* Otherwise, the variable must be obtained from the nearest
       enclosing `with'.  If there is no `with', then we can issue an
       "undefined variable" error now. */
    if (withLevel == -1)
        es.error<UndefinedVarError>("undefined variable '%1%'", es.symbols[name]).atPos(pos).debugThrow();
    for (auto * e = env.get(); e && !fromWith; e = e->up.get())
        fromWith = e->isWith;
    this->level = withLevel;
}

void ExprInheritFrom::bindVars(EvalState & es, const std::shared_ptr<const StaticEnv> & env)
{
    if (es.debugRepl)
        es.exprEnvs.insert(std::make_pair(this, env));
}

void ExprSelect::bindVars(EvalState & es, const std::shared_ptr<const StaticEnv> & env)
{
    if (es.debugRepl)
        es.exprEnvs.insert(std::make_pair(this, env));

    e->bindVars(es, env);
    baseIsVar = dynamic_cast<ExprVar *>(e);
    if (def)
        def->bindVars(es, env);
    for (auto & i : getAttrPath())
        if (!i.symbol)
            i.expr->bindVars(es, env);
}

void ExprOpHasAttr::bindVars(EvalState & es, const std::shared_ptr<const StaticEnv> & env)
{
    if (es.debugRepl)
        es.exprEnvs.insert(std::make_pair(this, env));

    e->bindVars(es, env);
    for (auto & i : attrPath)
        if (!i.symbol)
            i.expr->bindVars(es, env);
}

/* The environment of a scope that bindVars opens. Only the debugger keeps
   one past the bindVars call that made it. Otherwise it comes from a
   stack of environments that the thread keeps, which scopes use in order
   since they nest; the pointer to it owns nothing, so it costs no
   allocation once the stack is deep enough, and copying the pointer costs
   no atomic operations. A frame only holds this guard, so bindVars nests
   as deep as it did */
class StaticEnvScope
{
    struct Stack
    {
        /* Deque, so that the environments never move */
        std::deque<StaticEnv> envs;
        size_t used = 0;
    };

    static Stack & stack()
    {
        thread_local Stack s;
        return s;
    }

    StaticEnv * env = nullptr;

public:
    StaticEnvScope() = default;
    StaticEnvScope(const StaticEnvScope &) = delete;
    StaticEnvScope & operator=(const StaticEnvScope &) = delete;

    [[gnu::noinline]] std::shared_ptr<const StaticEnv>
    makeConst(EvalState & es, ExprWith * isWith, const std::shared_ptr<const StaticEnv> & up)
    {
        return make(es, isWith, up);
    }

    /* Out of line, so that its locals stay out of the frames of the
       recursion */
    [[gnu::noinline]] std::shared_ptr<StaticEnv>
    make(EvalState & es, ExprWith * isWith, const std::shared_ptr<const StaticEnv> & up, size_t expectedSize = 0)
    {
        if (es.debugRepl)
            return std::make_shared<StaticEnv>(isWith, up, expectedSize);
        assert(!env);
        auto & st = stack();
        if (st.used == st.envs.size())
            st.envs.emplace_back(nullptr, nullptr);
        env = &st.envs[st.used++];
        env->isWith = isWith;
        env->up = up;
        env->vars.clear();
        env->vars.reserve(expectedSize);
        return std::shared_ptr<StaticEnv>(std::shared_ptr<void>(), env);
    }

    ~StaticEnvScope()
    {
        if (env)
            release();
    }

private:

    [[gnu::noinline]] void release()
    {
        env->up = nullptr;
        if (env->vars.capacity() > 4096)
            env->vars = {};
        stack().used--;
    }
};

std::shared_ptr<const StaticEnv>
ExprAttrs::bindInheritSources(EvalState & es, const std::shared_ptr<const StaticEnv> & env, StaticEnvScope & scope)
{
    if (!inheritFromExprs)
        return nullptr;

    // the inherit (from) source values are inserted into an env of its own, which
    // does not introduce any variable names.
    // analysis must see an empty env, or an env that contains only entries with
    // otherwise unused names to not interfere with regular names. the parser
    // has already filled all exprs that access this env with appropriate level
    // and displacement, and nothing else is allowed to access it. ideally we'd
    // not even *have* an expr that grabs anything from this env since it's fully
    // invisible, but the evaluator does not allow for this yet.
    auto inner = scope.make(es, nullptr, env);
    for (auto from : *inheritFromExprs)
        from->bindVars(es, env);

    return inner;
}

void ExprAttrs::AttrDefs::mergeAppended()
{
    /* Most sets are small: shift each appended one into place */
    if (v.size() <= 32) {
        for (size_t i = inOrder; i < v.size(); i++) {
            auto x = v[i];
            size_t j = i;
            for (; j > 0 && x.first < v[j - 1].first; j--)
                v[j] = v[j - 1];
            v[j] = x;
        }
        inOrder = v.size();
        return;
    }
    auto mid = v.begin() + inOrder;
    std::sort(mid, v.end(), [](auto & a, auto & b) { return a.first < b.first; });
    /* Back to front, so that only the appended ones need a copy */
    thread_local std::vector<value_type> tail;
    tail.assign(mid, v.end());
    size_t a = inOrder, b = tail.size(), k = v.size();
    while (b > 0)
        if (a > 0 && tail[b - 1].first < v[a - 1].first)
            v[--k] = v[--a];
        else
            v[--k] = tail[--b];
    if (tail.capacity() > 4096)
        tail = {};
    inOrder = v.size();
}

void ExprAttrs::moveDataToAllocator(std::pmr::polymorphic_allocator<char> & alloc)
{
    /* What the parser made is there already */
    if (attrs->get_allocator() == alloc && dynamicAttrs->get_allocator() == alloc
        && (!inheritFromExprs || inheritFromExprs->get_allocator() == alloc))
        return;
    AttrDefs newAttrs{std::move(*attrs), alloc};
    attrs.emplace(std::move(newAttrs), alloc);
    DynamicAttrDefs newDynamicAttrs{std::move(*dynamicAttrs), alloc};
    dynamicAttrs.emplace(std::move(newDynamicAttrs), alloc);
    if (inheritFromExprs)
        inheritFromExprs = std::make_unique<std::pmr::vector<Expr *>>(std::move(*inheritFromExprs), alloc);
}

/* The environment of a `rec` set or a `let`. Out of line, so that the
   frames of the recursion stay as small as they were */
[[gnu::noinline]] static std::shared_ptr<const StaticEnv> makeAttrsEnv(
    EvalState & es, const std::shared_ptr<const StaticEnv> & env, StaticEnvScope & scope, ExprAttrs::AttrDefs & attrs)
{
    auto newEnv = scope.make(es, nullptr, env, attrs.size());

    Displacement displ = 0;
    for (auto & i : attrs)
        newEnv->vars.emplace_back(i.first, i.second.displ = displ++);
    return newEnv;
}

void ExprAttrs::bindVars(EvalState & es, const std::shared_ptr<const StaticEnv> & env)
{
    moveDataToAllocator(es.mem.exprs.alloc);

    if (es.debugRepl)
        es.exprEnvs.insert(std::make_pair(this, env));

    if (recursive) {
        StaticEnvScope scope, inheritScope;
        auto newEnv = makeAttrsEnv(es, env, scope, *attrs);

        // No need to sort newEnv since attrs is in sorted order.

        auto inheritFromEnv = bindInheritSources(es, newEnv, inheritScope);
        for (auto & i : *attrs)
            i.second.e->bindVars(es, i.second.chooseByKind(newEnv, env, inheritFromEnv));

        for (auto & i : *dynamicAttrs) {
            i.nameExpr->bindVars(es, newEnv);
            i.valueExpr->bindVars(es, newEnv);
        }
    } else {
        StaticEnvScope inheritScope;
        auto inheritFromEnv = bindInheritSources(es, env, inheritScope);

        for (auto & i : *attrs)
            i.second.e->bindVars(es, i.second.chooseByKind(env, env, inheritFromEnv));

        for (auto & i : *dynamicAttrs) {
            i.nameExpr->bindVars(es, env);
            i.valueExpr->bindVars(es, env);
        }
    }
}

void ExprList::bindVars(EvalState & es, const std::shared_ptr<const StaticEnv> & env)
{
    if (es.debugRepl)
        es.exprEnvs.insert(std::make_pair(this, env));

    for (auto & i : elems)
        i->bindVars(es, env);
}

/* Out of line, so that the frames of the recursion stay as small as they
   were */
[[gnu::noinline]] static std::shared_ptr<const StaticEnv> makeLambdaEnv(
    EvalState & es,
    const std::shared_ptr<const StaticEnv> & env,
    StaticEnvScope & scope,
    Symbol arg,
    const std::optional<Formals> & formals)
{
    auto newEnv = scope.make(es, nullptr, env, (formals ? formals->formals.size() : 0) + (!arg ? 0 : 1));

    Displacement displ = 0;

    if (arg)
        newEnv->vars.emplace_back(arg, displ++);

    if (formals) {
        for (auto & i : formals->formals)
            newEnv->vars.emplace_back(i.name, displ++);

        newEnv->sort();
    }
    return newEnv;
}

void ExprLambda::bindVars(EvalState & es, const std::shared_ptr<const StaticEnv> & env)
{
    if (es.debugRepl)
        es.exprEnvs.insert(std::make_pair(this, env));

    StaticEnvScope scope;
    auto formals = getFormals();
    auto newEnv = makeLambdaEnv(es, env, scope, arg, formals);

    if (formals)
        for (auto & i : formals->formals)
            if (i.def)
                i.def->bindVars(es, newEnv);

    body->bindVars(es, newEnv);
}

void ExprCall::moveDataToAllocator(std::pmr::polymorphic_allocator<char> & alloc)
{
    if (args->get_allocator() == alloc)
        return;
    std::pmr::vector<Expr *> newArgs{std::move(*args), alloc};
    args.emplace(std::move(newArgs), alloc);
}

void ExprCall::bindVars(EvalState & es, const std::shared_ptr<const StaticEnv> & env)
{
    moveDataToAllocator(es.mem.exprs.alloc);
    if (es.debugRepl)
        es.exprEnvs.insert(std::make_pair(this, env));

    fun->bindVars(es, env);
    funIsVar = dynamic_cast<ExprVar *>(fun);
    for (auto e : *args)
        e->bindVars(es, env);
}

void ExprLet::bindVars(EvalState & es, const std::shared_ptr<const StaticEnv> & env)
{
    attrs->moveDataToAllocator(es.mem.exprs.alloc);
    StaticEnvScope scope, inheritScope;
    auto newEnv = makeAttrsEnv(es, env, scope, *attrs->attrs);

    // No need to sort newEnv since attrs->attrs is in sorted order.

    auto inheritFromEnv = attrs->bindInheritSources(es, newEnv, inheritScope);
    for (auto & i : *attrs->attrs)
        i.second.e->bindVars(es, i.second.chooseByKind(newEnv, env, inheritFromEnv));

    if (es.debugRepl)
        es.exprEnvs.insert(std::make_pair(this, newEnv));

    body->bindVars(es, newEnv);
}

void ExprWith::bindVars(EvalState & es, const std::shared_ptr<const StaticEnv> & env)
{
    if (es.debugRepl)
        es.exprEnvs.insert(std::make_pair(this, env));

    parentWith = nullptr;
    for (auto * e = env.get(); e && !parentWith; e = e->up.get())
        parentWith = e->isWith;

    /* Does this `with' have an enclosing `with'?  If so, record its
       level so that `lookupVar' can look up variables in the previous
       `with' if this one doesn't contain the desired attribute. */
    const StaticEnv * curEnv;
    Level level;
    prevWith = 0;
    for (curEnv = env.get(), level = 1; curEnv; curEnv = curEnv->up.get(), level++)
        if (curEnv->isWith) {
            assert(level <= std::numeric_limits<uint32_t>::max());
            prevWith = level;
            break;
        }

    attrs->bindVars(es, env);
    StaticEnvScope scope;
    body->bindVars(es, scope.makeConst(es, this, env));
}

void ExprIf::bindVars(EvalState & es, const std::shared_ptr<const StaticEnv> & env)
{
    if (es.debugRepl)
        es.exprEnvs.insert(std::make_pair(this, env));

    cond->bindVars(es, env);
    then->bindVars(es, env);
    else_->bindVars(es, env);
}

void ExprAssert::bindVars(EvalState & es, const std::shared_ptr<const StaticEnv> & env)
{
    if (es.debugRepl)
        es.exprEnvs.insert(std::make_pair(this, env));

    cond->bindVars(es, env);
    body->bindVars(es, env);
}

void ExprOpNot::bindVars(EvalState & es, const std::shared_ptr<const StaticEnv> & env)
{
    if (es.debugRepl)
        es.exprEnvs.insert(std::make_pair(this, env));

    e->bindVars(es, env);
}

void ExprConcatStrings::bindVars(EvalState & es, const std::shared_ptr<const StaticEnv> & env)
{
    if (es.debugRepl)
        es.exprEnvs.insert(std::make_pair(this, env));

    for (auto & i : this->es)
        i.second->bindVars(es, env);
}

void ExprPos::bindVars(EvalState & es, const std::shared_ptr<const StaticEnv> & env)
{
    if (es.debugRepl)
        es.exprEnvs.insert(std::make_pair(this, env));
}

/* Replacing local symbols. */

void ExprVar::remapSymbols(const SymbolRemap & remap)
{
    name = remap(name);
}

static void remapAttrPath(std::span<AttrName> attrPath, const SymbolRemap & remap)
{
    for (auto & i : attrPath)
        if (i.symbol)
            i.symbol = remap(i.symbol);
        else
            i.expr->remapSymbols(remap);
}

void ExprSelect::remapSymbols(const SymbolRemap & remap)
{
    e->remapSymbols(remap);
    if (def)
        def->remapSymbols(remap);
    remapAttrPath({attrPathStart, nAttrPath}, remap);
}

void ExprOpHasAttr::remapSymbols(const SymbolRemap & remap)
{
    e->remapSymbols(remap);
    remapAttrPath(attrPath, remap);
}

void ExprAttrs::remapSymbols(const SymbolRemap & remap)
{
    for (auto & [name, def] : *attrs) {
        name = remap(name);
        def.e->remapSymbols(remap);
    }
    attrs->resort();
    for (auto & i : *dynamicAttrs) {
        i.nameExpr->remapSymbols(remap);
        i.valueExpr->remapSymbols(remap);
    }
    if (inheritFromExprs)
        for (auto e : *inheritFromExprs)
            e->remapSymbols(remap);
}

void ExprList::remapSymbols(const SymbolRemap & remap)
{
    for (auto e : elems)
        e->remapSymbols(remap);
}

void ExprLambda::remapSymbols(const SymbolRemap & remap)
{
    name = remap(name);
    arg = remap(arg);
    if (hasFormals) {
        std::span<Formal> formals{formalsStart, nFormals};
        for (auto & i : formals) {
            i.name = remap(i.name);
            if (i.def)
                i.def->remapSymbols(remap);
        }
        auto less = [](const Formal & a, const Formal & b) { return a.name < b.name; };
        if (!std::is_sorted(formals.begin(), formals.end(), less))
            std::sort(formals.begin(), formals.end(), less);
    }
    body->remapSymbols(remap);
}

void ExprCall::remapSymbols(const SymbolRemap & remap)
{
    fun->remapSymbols(remap);
    for (auto e : *args)
        e->remapSymbols(remap);
}

void ExprLet::remapSymbols(const SymbolRemap & remap)
{
    attrs->remapSymbols(remap);
    body->remapSymbols(remap);
}

void ExprWith::remapSymbols(const SymbolRemap & remap)
{
    attrs->remapSymbols(remap);
    body->remapSymbols(remap);
}

void ExprIf::remapSymbols(const SymbolRemap & remap)
{
    cond->remapSymbols(remap);
    then->remapSymbols(remap);
    else_->remapSymbols(remap);
}

void ExprAssert::remapSymbols(const SymbolRemap & remap)
{
    cond->remapSymbols(remap);
    body->remapSymbols(remap);
}

void ExprOpNot::remapSymbols(const SymbolRemap & remap)
{
    e->remapSymbols(remap);
}

void ExprConcatStrings::remapSymbols(const SymbolRemap & remap)
{
    for (auto & [pos, e] : es)
        e->remapSymbols(remap);
}

/* Storing function names. */

void Expr::setName(Symbol name) {}

void ExprLambda::setName(Symbol name)
{
    this->name = name;
    body->setName(name);
}

std::string ExprLambda::showNamePos(const EvalState & state) const
{
    std::string id(name ? concatStrings("'", state.symbols[name], "'") : "anonymous function");
    return fmt("%1% at %2%", id, state.positions[pos]);
}

void ExprLambda::setDocComment(DocComment docComment)
{
    // RFC 145 specifies that the innermost doc comment wins.
    // See https://github.com/NixOS/rfcs/blob/master/rfcs/0145-doc-strings.md#ambiguous-placement
    if (!this->docComment) {
        this->docComment = docComment;

        // Curried functions are defined by putting a function directly
        // in the body of another function. To render docs for those, we
        // need to propagate the doc comment to the innermost function.
        //
        // If we have our own comment, we've already propagated it, so this
        // belongs in the same conditional.
        body->setDocComment(docComment);
    }
};

/* Symbol table. */

size_t SymbolTable::totalSize() const
{
    size_t n = 0;
    dump([&](SymbolStr s) { n += s.size(); });
    return n;
}

std::string DocComment::getInnerText(const PosTable & positions) const
{
    auto beginPos = positions[begin];
    auto endPos = positions[end];
    auto docCommentStr = beginPos.getSnippetUpTo(endPos).value_or("");

    // Strip "/**" and "*/"
    constexpr size_t prefixLen = 3;
    constexpr size_t suffixLen = 2;
    std::string docStr = docCommentStr.substr(prefixLen, docCommentStr.size() - prefixLen - suffixLen);
    if (docStr.empty())
        return {};
    // Turn the now missing "/**" into indentation
    docStr = "   " + docStr;
    // Strip indentation (for the whole, potentially multi-line string)
    docStr = stripIndentation(docStr);
    return docStr;
}

/* ‘Cursed or’ handling.
 *
 * In parser.y, every use of expr_select in a production must call one of the
 * two below functions.
 *
 * To be removed by https://github.com/NixOS/nix/pull/11121
 */

void ExprCall::resetCursedOr()
{
    cursedOrEndPos.reset();
}

void ExprCall::warnIfCursedOr(const SymbolTable & symbols, const PosTable & positions)
{
    if (cursedOrEndPos.has_value()) {
        std::ostringstream out;
        out << "at " << positions[pos]
            << ": "
               "This expression uses `or` as an identifier in a way that will change in a future Nix release.\n"
               "Wrap this entire expression in parentheses to preserve its current meaning:\n"
               "    ("
            << positions[pos].getSnippetUpTo(positions[*cursedOrEndPos]).value_or("could not read expression")
            << ")\n"
               "Give feedback at https://github.com/NixOS/nix/pull/11121";
        warn("%s", out.str());
    }
}

} // namespace nix
