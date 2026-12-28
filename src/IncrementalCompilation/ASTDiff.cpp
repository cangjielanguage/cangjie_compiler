// Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#include "ASTDiff.h"
#include "cangjie/AST/Utils.h"
#include "cangjie/IncrementalCompilation/CompilationCache.h"
#include "CompilationCacheSerialization.h"

using namespace Cangjie;
using namespace Cangjie::AST;
using namespace Cangjie::IncrementalCompilation;

namespace {
class OrderDiffCompare {
public:
    // `compareExclude`: exclude these decls when comparing order. In current implementation, these are added decls.
    // parameter `mod`: extract info of added top-level and member OOEAffectedDecl from
    OrderDiffCompare(const RawMangled2DeclMap& mangled2Decl, const CachedFileMap& cachedFileMap,
        const FileMap& curFileMap, const ModifiedDecls& mod)
        : md{mangled2Decl}, exc{GetAddedDecls(mod)}
    {
        for (auto& [file, l1]: cachedFileMap) {
            auto it = curFileMap.find(file);
            if (it == curFileMap.cend()) {
                continue;
            }
            auto& l2 = it->second;
            for (auto decl : CompareOrders(l1, l2)) {
                orderChanges.push_back(decl);
            }
        }
        CachedFileMap::mapped_type e{};
        for (auto& [file, l2]: curFileMap) {
            if (cachedFileMap.count(file) == 0) {
                for (auto decl : CompareOrders(e, l2)) {
                    orderChanges.push_back(decl);
                }
            }
        }
    }

    std::list<const Decl*> orderChanges;

private:
    static std::unordered_set<RawMangledName> GetAddedDecls(const ModifiedDecls& mod)
    {
        std::unordered_set<RawMangledName> res;
        for (auto decl : mod.added) {
            CJC_NULLPTR_CHECK(decl);
            if (IsOOEAffectedDecl(*decl)) { // OOEAffectedDecl never has member decl
                res.insert(decl->rawMangleName);
                continue;
            }
            for (auto member : GetMembers(*decl)) {
                if (IsOOEAffectedDecl(*member)) {
                    res.insert(member->rawMangleName);
                    continue;
                }
                for (auto mem1 : GetMembers(*member)) {
                    if (IsOOEAffectedDecl(*mem1)) {
                        res.insert(decl->rawMangleName);
                    }
                }
            }
        }

        for (auto& decl : mod.types) {
            for (auto member : GetMembers(*decl.first)) {
                if (IsOOEAffectedDecl(*member)) {
                    res.insert(member->rawMangleName);
                    continue;
                }
                for (auto mem1 : GetMembers(*member)) {
                    if (IsOOEAffectedDecl(*mem1)) {
                        res.insert(decl.first->rawMangleName);
                    }
                }
            }
        }
        return res;
    }

    static bool IsGV(const Decl& decl)
    {
        return IsGlobalOrStaticVar(decl) || decl.astKind == ASTKind::VAR_WITH_PATTERN_DECL;
    }

    static std::unordered_map<RawMangledName, int> BuildGvidMap(const FileMap::mapped_type& cur)
    {
        std::unordered_map<RawMangledName, int> h{};
        for (FileMap::mapped_type::size_type i{0}; i < cur.size(); ++i) {
            h[cur[i]->rawMangleName] = cur[i]->hash.gvid;
        }
        return h;
    }

    static std::vector<int> BuildMaxids(const CachedFileMap::mapped_type& old,
        const std::unordered_map<RawMangledName, int>& gvidMap, const RawMangled2DeclMap& md)
    {
        // maxids[i+1] denotes max of
        //      maxids[j], where j < i && old[j] is gv
        //      id[old[i]], the order at which the decl old[i] appears in cur
        // maxids[0] = 0 is a dummy
        std::vector<int> maxids{0};
        int last{0};
        for (auto& b : old) {
            // not found in cur, this decl is removed from this file, skipped
            if (auto it = gvidMap.find(b); it == gvidMap.cend()) {
                continue;
            } else {
                int maxid = std::max(it->second, last);
                maxids.push_back(maxid);
                CJC_ASSERT(md.count(b) == 1);
                auto decl = md.at(b);
                // only gv has impact on other decls and therefore changes maxid of following decls
                if (IsGV(*decl)) {
                    last = maxid;
                }
            }
        }
        return maxids;
    }

    static void FindRecompileDeclsFromOrder(const CachedFileMap::mapped_type& old,
        const std::unordered_map<RawMangledName, int>& gvidMap, const std::vector<int>& maxids,
        const RawMangled2DeclMap& md, std::set<const Decl*>& result)
    {
        FileMap::mapped_type::size_type rid{0};
        for (FileMap::mapped_type::size_type i{0}; i < old.size(); ++i) {
            if (auto it = gvidMap.find(old[i]); it == gvidMap.cend()) {
                continue;
            } else {
                if (it->second < maxids[++rid]) {
                    result.insert(md.at(old[i]));
                }
            }
        }
    }

    static void FindRecompileDeclsFromFileMove(const FileMap::mapped_type& cur,
        const std::unordered_set<RawMangledName>& oldNames,
        const std::unordered_set<RawMangledName>& exclude, std::set<const Decl*>& result)
    {
        FileMap::mapped_type::size_type i = cur.size();
        while (i > 0) {
            i--;
            // added decls are excluded
            if (exclude.count(cur[i]->rawMangleName) == 1) {
                continue;
            }
            // name exists in old file, skip
            if (oldNames.count(cur[i]->rawMangleName) == 1) {
                continue;
            }
            /* Theoretically only other decls before it need recompile if a decl changes the file it belongs to.
               However, circular dependency among files can be formed with file change only.
               For example, in old compile:
                    file 1: a, b(use a)
                    file 2: c, d(use c)
               in new compile:
                    file 1: d, a
                    file 2: b, c
                since the decls moved are b and d, and there are no decls before them respectively, no decl is to
                be recompiled. This is however incorrect, because in the new compilation a circular depdency on
                the two files emerge. By recompiling all decls that have file change, this error is fixed.
            */
            result.insert(cur[i]);
            // file changed gv, add all decls preceding it into recompile
            if (IsGV(*cur[i])) {
                // this new gv, however, need not recompile
                for (FileMap::mapped_type::size_type j{0}; j < i; ++j) {
                    result.insert(cur[j]);
                }
                break;
            }
        }
    }

    std::set<const Decl*> CompareOrders(const CachedFileMap::mapped_type& old,
        const FileMap::mapped_type& cur)
    {
        // gvid in the second compilation
        auto gvidMap = BuildGvidMap(cur);
        auto maxids = BuildMaxids(old, gvidMap, md);
        std::set<const Decl*> res;
        // result part I: if any decl preceding the decl in the cache has larger gvid than it in incremental, the decl
        // needs recompile
        FindRecompileDeclsFromOrder(old, gvidMap, maxids, md, res);
        // result part II: for a decl that is moved to this file, recompiles it; if there is any decl preceding it in
        // incremental, they need recompile
        // store the names in the old file, used to check that a decl is moved to this file
        std::unordered_set<RawMangledName> oldNames{old.cbegin(), old.cend()};
        FindRecompileDeclsFromFileMove(cur, oldNames, exc, res);
        return res;
    }

    const RawMangled2DeclMap& md;
    std::unordered_set<RawMangledName> exc;
};

class ASTDiffImpl {
public:
    explicit ASTDiffImpl(const ASTDiffArgs& args) : mangled2Decl{&args.rawMangleName2DeclMap}
    {
        // Direct extensions of the same type share a mangled name across packages. Resolve each change
        // against its own package before combining the lookup tables for dependency analysis.
        CompareCommonDecls(args.prevCache.curPkgASTCache, args.astCacheInfo);
        OrderDiffCompare cp{args.rawMangleName2DeclMap, args.prevCache.fileMap, args.curFileMap, ret};
        ret.orderChanges = std::move(cp.orderChanges);

        mangled2Decl = &args.importedMangled2Decl;
        CompareCommonDecls(args.prevCache.importedASTCache, args.curImports);
    }

    ModifiedDecls ret{};

private:
    Ptr<const RawMangled2DeclMap> mangled2Decl;

    void CompareCommonDecls(const ASTCache& cached, const ASTCache& cur)
    {
        for (auto& [mangled, topDecl] : cached) {
            auto curIt = cur.find(mangled);
            if (curIt == cur.end()) {
                CollectDeletedTopLevelDecl(mangled, topDecl);
                continue;
            }
            auto& curDecl{curIt->second};
            CompareTopLevelDecl(topDecl, curDecl, mangled);
        }
        for (auto& [mangled, _] : cur) {
            if (auto cachedIt = cached.find(mangled); cachedIt == cached.end()) {
                CJC_ASSERT(mangled2Decl->count(mangled) == 1);
                CJC_NULLPTR_CHECK(mangled2Decl->at(mangled));
                CollectAddedTopLevelDecl(*mangled2Decl->at(mangled));
            }
        }
    }

    void CollectAddedTopLevelDecl(const AST::Decl& decl)
    {
        ret.added.push_back(&decl);
    }

    void CollectDeletedTopLevelDecl(const RawMangledName& mangled, const TopLevelDeclCache& topDecl)
    {
        if (topDecl.astKind == static_cast<uint8_t>(ASTKind::TYPE_ALIAS_DECL)) {
            ret.deletedTypeAlias.push_back(mangled);
        } else {
            ret.deletes.push_back(mangled);
        }
        for (auto& p : topDecl.members) {
            ret.deletes.push_back(p.rawMangle);
        }
    }

    void CompareMemberDecl(TypeChange& typeChange, const MemberDeclCache& cached, const MemberDeclCache& cur)
    {
        CommonChange r{};
        r.decl = mangled2Decl->at(cur.rawMangle);
        r.srcUse = cached.srcUse != cur.srcUse;
        r.body = cached.bodyHash != cur.bodyHash;
        r.sig = cached.sigHash != cur.sigHash;
        if (r) {
            typeChange.changed.push_back(r);
        }
        CompareMembers(typeChange, cached.members, cur.members);
    }

    // compare all members of two decls. the order of decls is ignored
    void CompareMembers(
        TypeChange& typeChange, const std::vector<MemberDeclCache>& cached, const std::vector<MemberDeclCache>& cur)
    {
        auto sortedCache = ToSorted(cached, [](auto& a, auto& b) { return a.rawMangle < b.rawMangle; });
        auto sortedCur = ToSorted(cur, [](auto& a, auto& b) { return a.rawMangle < b.rawMangle; });
        auto cachedIt = sortedCache.cbegin();
        auto curIt = sortedCur.cbegin();
        while (cachedIt != sortedCache.cend() && curIt != sortedCur.cend()) {
            if ((*cachedIt)->rawMangle < (*curIt)->rawMangle) {
                typeChange.del.push_back((*cachedIt)->rawMangle);
                for (auto childDel : (*cachedIt)->members) {
                    typeChange.del.push_back(childDel.rawMangle);
                }
                ++cachedIt;
                continue;
            }
            if ((*cachedIt)->rawMangle > (*curIt)->rawMangle) {
                typeChange.added.push_back(mangled2Decl->at((*curIt++)->rawMangle));
                continue;
            }
            CompareMemberDecl(typeChange, **cachedIt++, **curIt++);
        }
        while (cachedIt != sortedCache.cend()) {
            typeChange.del.push_back((*cachedIt)->rawMangle);
            // For deleted property, we should also add the getter/setter into the list
            for (auto childDel : (*cachedIt)->members) {
                typeChange.del.push_back(childDel.rawMangle);
            }
            ++cachedIt;
        }
        while (curIt != sortedCur.cend()) {
            typeChange.added.push_back(mangled2Decl->at((*curIt++)->rawMangle));
        }
    }

    TypeChange CompareTypeDecl(const TopLevelDeclCache& cached, const TopLevelDeclCache& cur)
    {
        TypeChange typeChange{};
        typeChange.instVar = cached.instVarHash != cur.instVarHash;
        typeChange.virtFun = cached.virtHash != cur.virtHash;
        typeChange.sig = cached.sigHash != cur.sigHash;
        typeChange.srcUse = cached.srcUse != cur.srcUse;
        typeChange.body = cached.bodyHash != cur.bodyHash;
        CompareMembers(typeChange, cached.members, cur.members);
        // compare extends with typerel
        return typeChange;
    }

    static CommonChange CommonCompare(const TopLevelDeclCache& a, const TopLevelDeclCache& b, const AST::Decl& decl)
    {
        return {&decl, a.sigHash != b.sigHash, a.srcUse != b.srcUse, a.bodyHash != b.bodyHash};
    }

    void CompareTopLevelDecl(
        const TopLevelDeclCache& cachedDecl, const TopLevelDeclCache curDecl, const RawMangledName& mangled)
    {
        auto decl = mangled2Decl->at(mangled);
        switch (decl->astKind) {
            case ASTKind::TYPE_ALIAS_DECL:
                if (cachedDecl.sigHash != curDecl.sigHash) {
                    ret.aliases.push_back(RawStaticCast<const TypeAliasDecl*>(decl));
                }
                break;
            case ASTKind::FUNC_DECL:
            case ASTKind::MACRO_DECL:
            case ASTKind::MAIN_DECL:
            case ASTKind::VAR_DECL:
            case ASTKind::VAR_WITH_PATTERN_DECL:
                if (auto change = CommonCompare(cachedDecl, curDecl, *decl)) {
                    (void)ret.commons.emplace(decl, std::move(change));
                }
                break;
            default:
                if (auto change = CompareTypeDecl(cachedDecl, curDecl)) {
                    (void)ret.types.emplace(RawStaticCast<const InheritableDecl*>(decl), std::move(change));
                }
                break;
        }
    }
};
}

namespace Cangjie {
std::ostream& operator<<(std::ostream& out, const GlobalVarIndex& id)
{
    return out << '(' << id.file << ", " << id.id << ')';
}
}

namespace Cangjie::IncrementalCompilation {
ASTDiffResult ASTDiff(ASTDiffArgs&& args)
{
    ASTDiffImpl impl{args};
    args.importedMangled2Decl.insert(args.rawMangleName2DeclMap.begin(), args.rawMangleName2DeclMap.end());
    return {std::move(impl.ret), std::move(args.importedMangled2Decl)};
}
}
