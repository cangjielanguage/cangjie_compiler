// Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

/**
 * @file
 * This file implements the AST Loader related classes.
 */

#include "ASTLoaderImpl.h"

#include "cangjie/AST/ASTCasting.h"
#include "cangjie/AST/Node.h"
#include "cangjie/AST/Utils.h"
#include "cangjie/Basic/DiagnosticEngine.h"
#include "cangjie/Basic/Version.h"
#include "cangjie/Modules/CjoVersion.h"
#include "cangjie/Option/Option.h"
#include "cangjie/Utils/CheckUtils.h"
#include "cangjie/Utils/ICEUtil.h"
#include "cangjie/Utils/Utils.h"
#include "flatbuffers/CjoFormat_generated.h"

using namespace Cangjie;
using namespace AST;

namespace Cangjie {
namespace {
std::string ReadPackageVersionForDiagnostic(const std::vector<uint8_t>& data)
{
    if (data.size() < sizeof(flatbuffers::uoffset_t)) {
        return {};
    }

    flatbuffers::Verifier verifier(data.data(), data.size(), FB_MAX_DEPTH, FB_MAX_TABLES);
    auto rootOffset = verifier.VerifyOffset(0);
    if (rootOffset == 0) {
        return {};
    }
    auto packageAddress = data.data() + rootOffset;
    if (!verifier.VerifyTableStart(packageAddress)) {
        return {};
    }
    auto package = reinterpret_cast<const PackageFormat::Package*>(packageAddress);
    auto table = reinterpret_cast<const flatbuffers::Table*>(packageAddress);
    auto versionOffset = table->GetOptionalFieldOffset(PackageFormat::Package::VT_VERSION);
    if (versionOffset == 0 || !verifier.VerifyOffset(packageAddress, versionOffset)) {
        return {};
    }
    auto version = package->version();
    if (version == nullptr || !verifier.VerifyString(version)) {
        return {};
    }
    return version->str();
}

// Result of comparing a cjo file's version against the version the current compiler supports.
enum class CjoVersionCompat : uint8_t {
    // Same major and cjo's minor <= compiler's minor: the cjo can be read.
    COMPATIBLE,
    // cjo's major differs from the compiler's: neither forward nor backward compatible.
    MAJOR_MISMATCH,
    // Same major but cjo's minor is greater than the compiler's: produced by a newer compiler,
    // the current compiler cannot read it.
    MINOR_TOO_NEW,
};

// Outcome of ordering two cjo versions for semantic branching.
enum class CjoVersionOrder : uint8_t {
    // 'lhs' is older than 'rhs' on the compatibility line: same major and lhs.minor < rhs.minor.
    OLDER,
    // 'lhs' and 'rhs' are the same on the compatibility line: same major and lhs.minor == rhs.minor.
    EQUAL,
    // 'lhs' is newer than 'rhs' on the compatibility line: same major and lhs.minor > rhs.minor.
    NEWER,
    // 'lhs' and 'rhs' belong to different majors: incomparable for semantic branching.
    DIFFERENT_MAJOR,
};

// Version rule applied by ASTLoaderImpl::CheckCjoVersion as one step of the load pipeline.
// major is exact match: any mismatch (older or newer) is incompatible. Same major: only backward
// compatible, a cjo whose minor is greater than the compiler's was produced by a newer compiler
// and must be refused. patch is not part of the compatibility contract.
CjoVersionCompat CheckCjoVersionCompat(uint8_t cjoMajor, uint8_t cjoMinor)
{
    if (cjoMajor != CJO_MAJOR_VERSION) {
        return CjoVersionCompat::MAJOR_MISMATCH;
    }
    if (cjoMinor > CJO_MINOR_VERSION) {
        return CjoVersionCompat::MINOR_TOO_NEW;
    }
    return CjoVersionCompat::COMPATIBLE;
}

// Order two cjo versions along the compatibility line: versions on different majors are
// incomparable; within the same major only the minor segment orders versions; patch is
// intentionally ignored, so two versions that differ only in patch are EQUAL. This is the
// primitive behind ASTLoader's "is the loaded cjo at least / at most / exactly version X"
// queries: a newer compiler may branch on the cjo version it reads to apply the right
// semantic for older formats.
CjoVersionOrder CompareCjoVersion(uint8_t lhsMajor, uint8_t lhsMinor, uint8_t rhsMajor, uint8_t rhsMinor)
{
    if (lhsMajor != rhsMajor) {
        return CjoVersionOrder::DIFFERENT_MAJOR;
    }
    if (lhsMinor < rhsMinor) {
        return CjoVersionOrder::OLDER;
    }
    if (lhsMinor > rhsMinor) {
        return CjoVersionOrder::NEWER;
    }
    return CjoVersionOrder::EQUAL;
}

// Whether the cjo version (cjoMajor, cjoMinor) satisfies an in-major requirement
// (requiredMajor, requiredMinor). They return false when the majors differ, since a cross-major
// version has no defined ordering and cannot satisfy an in-major requirement.
//   - VersionAtLeast: same major and cjo's minor >= requiredMinor (a cjo produced by a
//     compiler at or after the required version; the semantics introduced at 'requiredMinor'
//     are guaranteed present).
//   - VersionAtMost:  same major and cjo's minor <= requiredMinor (a cjo produced before
//     or at the required version; semantics removed/changed after 'requiredMinor' are absent).
//   - VersionExactly: same major and cjo's minor == requiredMinor.
// patch is not a parameter: it never participates in the compatibility contract.
bool VersionAtLeast(uint8_t cjoMajor, uint8_t cjoMinor, uint8_t requiredMajor, uint8_t requiredMinor)
{
    auto order = CompareCjoVersion(cjoMajor, cjoMinor, requiredMajor, requiredMinor);
    return order == CjoVersionOrder::EQUAL || order == CjoVersionOrder::NEWER;
}

bool VersionAtMost(uint8_t cjoMajor, uint8_t cjoMinor, uint8_t requiredMajor, uint8_t requiredMinor)
{
    auto order = CompareCjoVersion(cjoMajor, cjoMinor, requiredMajor, requiredMinor);
    return order == CjoVersionOrder::EQUAL || order == CjoVersionOrder::OLDER;
}

bool VersionExactly(uint8_t cjoMajor, uint8_t cjoMinor, uint8_t requiredMajor, uint8_t requiredMinor)
{
    return CompareCjoVersion(cjoMajor, cjoMinor, requiredMajor, requiredMinor) == CjoVersionOrder::EQUAL;
}

// Map a serialized annotation kind to the AST annotation it denotes. Kinds that carry
// extra payload (TEST_REGISTER attributes, compile-time visibility) are completed by the
// caller; a kind this compiler does not model yields no value and is refused there.
std::optional<AnnotationKind> DecodeAnnotationKind(PackageFormat::AnnoKind kind)
{
    switch (kind) {
        case PackageFormat::AnnoKind_ArkTS:
            return AnnotationKind::ARKTS;
        case PackageFormat::AnnoKind_Deprecated:
            return AnnotationKind::DEPRECATED;
        case PackageFormat::AnnoKind_TestRegistration:
            return AnnotationKind::ATTRIBUTE;
        case PackageFormat::AnnoKind_Frozen:
            return AnnotationKind::FROZEN;
        case PackageFormat::AnnoKind_JavaMirror:
            return AnnotationKind::JAVA_MIRROR;
        case PackageFormat::AnnoKind_JavaImpl:
            return AnnotationKind::JAVA_IMPL;
        case PackageFormat::AnnoKind_JavaHasDefault:
            return AnnotationKind::JAVA_HAS_DEFAULT;
        case PackageFormat::AnnoKind_ObjCMirror:
            return AnnotationKind::OBJ_C_MIRROR;
        case PackageFormat::AnnoKind_ObjCImpl:
            return AnnotationKind::OBJ_C_IMPL;
        case PackageFormat::AnnoKind_ForeignName:
            return AnnotationKind::FOREIGN_NAME;
        case PackageFormat::AnnoKind_Custom:
            return AnnotationKind::CUSTOM;
        case PackageFormat::AnnoKind_Annotation:
            return AnnotationKind::ANNOTATION;
        case PackageFormat::AnnoKind_Java:
            return AnnotationKind::JAVA;
        case PackageFormat::AnnoKind_ObjC:
            return AnnotationKind::OBJ_C;
        case PackageFormat::AnnoKind_RawValue:
            return AnnotationKind::ARKTS_RAW_VALUE;
        case PackageFormat::AnnoKind_HasThis:
            return AnnotationKind::ARKTS_HAS_THIS;
        default:
            return std::nullopt;
    }
}
} // namespace

const std::unordered_map<PackageFormat::AccessLevel, AST::AccessLevel> ACCESS_LEVEL_RMAP = {
#define ACCESS_LEVEL(AST_KIND, FBS_KIND) {PackageFormat::AccessLevel_##FBS_KIND, AST::AccessLevel::AST_KIND},
#include "Mapping.h"
#undef ACCESS_LEVEL
};

const std::unordered_map<PackageFormat::AccessModifier, std::pair<TokenKind, AST::Attribute>> ACCESS_MODIFIER_RMAP = {
#define ACCESS_MODIFIER(AST_KIND, FBS_KIND)                                                                            \
    {PackageFormat::AccessModifier_##FBS_KIND, {TokenKind::AST_KIND, AST::Attribute::AST_KIND}},
#include "Mapping.h"
#undef ACCESS_MODIFIER
};

const std::unordered_map<PackageFormat::BuiltInType, AST::BuiltInType> BUILTIN_TYPE_RMAP = {
#define BUILTIN_TYPE(AST_KIND, FBS_KIND) {PackageFormat::BuiltInType_##FBS_KIND, AST::BuiltInType::AST_KIND},
#include "Mapping.h"
#undef BUILTIN_TYPE
};

const std::unordered_map<PackageFormat::OverflowPolicy, OverflowStrategy> STRATEGY_RMAP = {
#define OVERFLOW_STRATEGY(AST_KIND, FBS_KIND) {PackageFormat::OverflowPolicy_##FBS_KIND, OverflowStrategy::AST_KIND},
#include "Mapping.h"
#undef OVERFLOW_STRATEGY
};

const std::unordered_map<PackageFormat::TypeKind, AST::TypeKind> TYPE_KIND_RMAP = {
#define TYPE_KIND(AST_KIND, FBS_KIND) {PackageFormat::TypeKind_##FBS_KIND, AST::TypeKind::AST_KIND},
#include "Mapping.h"
#undef TYPE_KIND
};

const std::unordered_map<PackageFormat::OperatorKind, TokenKind> OP_KIND_RMAP = {
#define OPERATOR_KIND(AST_KIND, FBS_KIND) {PackageFormat::OperatorKind_##FBS_KIND, TokenKind::AST_KIND},
#include "Mapping.h"
#undef OPERATOR_KIND
};

const std::unordered_map<PackageFormat::CallKind, AST::CallKind> CALL_KIND_RMAP = {
#define CALL_KIND(AST_KIND, FBS_KIND) {PackageFormat::CallKind_##FBS_KIND, AST::CallKind::AST_KIND},
#include "Mapping.h"
#undef CALL_KIND
};

const std::unordered_map<PackageFormat::LitConstKind, AST::LitConstKind> LIT_CONST_KIND_RMAP = {
#define LIT_CONST_KIND(AST_KIND, FBS_KIND) {PackageFormat::LitConstKind_##FBS_KIND, AST::LitConstKind::AST_KIND},
#include "Mapping.h"
#undef LIT_CONST_KIND
};

const std::unordered_map<PackageFormat::StringKind, AST::StringKind> STRING_KIND_RMAP = {
#define STRING_KIND(AST_KIND, FBS_KIND) {PackageFormat::StringKind_##FBS_KIND, AST::StringKind::AST_KIND},
#include "Mapping.h"
#undef STRING_KIND
};

const std::unordered_map<PackageFormat::ForInKind, AST::ForInKind> FOR_IN_KIND_RMAP = {
#define FOR_IN_KIND(AST_KIND, FBS_KIND) {PackageFormat::ForInKind_##FBS_KIND, AST::ForInKind::AST_KIND},
#include "Mapping.h"
#undef FOR_IN_KIND
};
} // namespace Cangjie

namespace {
template <typename DeclT> void SetDeclBody(DeclT& decl)
{
    if constexpr (std::is_same_v<DeclT, EnumDecl> || std::is_same_v<DeclT, ExtendDecl>) {
        decl.bodyScope = MakeOwned<DummyBody>();
    } else if constexpr (std::is_same_v<DeclT, FuncDecl>) {
        // 'funBody' will be loaded in 'LoadFuncDeclAdvancedInfo'.
    } else if constexpr (std::is_same_v<DeclT, ClassDecl>) {
        decl.body = MakeOwned<ClassBody>();
    } else if constexpr (std::is_same_v<DeclT, InterfaceDecl>) {
        decl.body = MakeOwned<InterfaceBody>();
    } else if constexpr (std::is_same_v<DeclT, StructDecl>) {
        decl.body = MakeOwned<StructBody>();
    } else {
        // Always false, not reachable, guarantees this function is not used in unexpected situations.
        static_assert(std::is_same_v<DeclT, Decl>);
    }
}

void SetOuterDeclForParamDecl(FuncDecl& func, Decl& parentDecl)
{
    if (func.funcBody->paramLists.empty()) {
        return;
    }
    for (auto& param : func.funcBody->paramLists[0]->params) {
        if (param->desugarDecl) {
            param->desugarDecl->outerDecl = &parentDecl;
        }
    }
}

void SetOuterDeclForSetterAndGetter(PropDecl& propDecl)
{
    for (auto& it : propDecl.setters) {
        it->propDecl = &propDecl;
        it->outerDecl = propDecl.outerDecl;
        it->scopeLevel = propDecl.scopeLevel;
        it->isSetter = true;
    }
    for (auto& it : propDecl.getters) {
        it->propDecl = &propDecl;
        it->outerDecl = propDecl.outerDecl;
        it->scopeLevel = propDecl.scopeLevel;
        it->isGetter = true;
    }
}

// Used for set imported struct decls' member's scope level.
const uint32_t MEMBER_FUNC_SCOPE_LEVEL = 2;

void SetOuterDeclForMemberDecl(Decl& member, Decl& parentDecl)
{
    member.outerDecl = &parentDecl;
    member.scopeLevel = MEMBER_FUNC_SCOPE_LEVEL;
    if (auto propDecl = DynamicCast<PropDecl*>(&member); propDecl) {
        SetOuterDeclForSetterAndGetter(*propDecl);
    } else if (auto func = DynamicCast<FuncDecl*>(&member); func && func->funcBody) {
        SetOuterDeclForParamDecl(*func, parentDecl);
    }
}

inline bool DeclaredInDifferentFiles(const Decl& d1, const Decl& d2)
{
    return d1.curFile && d2.curFile && d1.curFile != d2.curFile;
}
} // namespace

ASTLoader::ASTLoader(std::vector<uint8_t>&& data, const std::string& fullPackageName, TypeManager& typeManager,
    const CjoManager& cjoManager, const GlobalOptions& opts)
{
    pImpl = MakeOwned<ASTLoaderImpl>(std::move(data), fullPackageName, typeManager, cjoManager, opts);
}

ASTLoader::~ASTLoader()
{
}

void ASTLoader::SetImportSourceCode(bool enable) const
{
    pImpl->SetImportSourceCode(enable);
}

std::string ASTLoader::GetImportedPackageName() const
{
    CJC_NULLPTR_CHECK(pImpl);
    return pImpl->importedPackageName;
}

std::vector<std::string> ASTLoader::ReadFileNames() const
{
    return pImpl->ReadFileNames();
}

std::vector<std::string> ASTLoader::ASTLoaderImpl::ReadFileNames() const
{
    std::vector<std::string> files;
    auto allFiles = package->allFiles();
    CJC_NULLPTR_CHECK(allFiles);
    for (uoffset_t i = 0; i < allFiles->size(); i++) {
        files.push_back(allFiles->Get(i)->str());
    }
    return files;
}

const std::vector<std::string> ASTLoader::GetDependentPackageNames() const
{
    std::vector<std::string> dep;
    (void)std::copy_if(pImpl->importedFullPackageNames.begin(), pImpl->importedFullPackageNames.end(),
        std::back_inserter(dep), [this](auto& it) { return it != pImpl->importedPackageName; });
    return dep;
}

ASTLoader::CjoVersionTriplet ASTLoader::GetCjoVersion() const
{
    CJC_NULLPTR_CHECK(pImpl);
    bool unused = false;
    return pImpl->GetCjoVersion(unused);
}

bool ASTLoader::HasCjoVersion() const
{
    CJC_NULLPTR_CHECK(pImpl);
    bool hasVersion = false;
    (void)pImpl->GetCjoVersion(hasVersion);
    return hasVersion;
}

bool ASTLoader::IsCjoVersionAtLeast(uint8_t requiredMajor, uint8_t requiredMinor) const
{
    CJC_NULLPTR_CHECK(pImpl);
    bool hasVersion = false;
    auto ver = pImpl->GetCjoVersion(hasVersion);
    if (!hasVersion) {
        // A cjo without a version cannot be proven to satisfy any in-major requirement.
        return false;
    }
    return VersionAtLeast(ver.major, ver.minor, requiredMajor, requiredMinor);
}

bool ASTLoader::IsCjoVersionAtMost(uint8_t requiredMajor, uint8_t requiredMinor) const
{
    CJC_NULLPTR_CHECK(pImpl);
    bool hasVersion = false;
    auto ver = pImpl->GetCjoVersion(hasVersion);
    if (!hasVersion) {
        return false;
    }
    return VersionAtMost(ver.major, ver.minor, requiredMajor, requiredMinor);
}

bool ASTLoader::IsCjoVersionExactly(uint8_t requiredMajor, uint8_t requiredMinor) const
{
    CJC_NULLPTR_CHECK(pImpl);
    bool hasVersion = false;
    auto ver = pImpl->GetCjoVersion(hasVersion);
    if (!hasVersion) {
        return false;
    }
    return VersionExactly(ver.major, ver.minor, requiredMajor, requiredMinor);
}

bool ASTLoader::ASTLoaderImpl::VerifyForData(const std::string& id)
{
    size_t size = data.size();
    // We need to verify the size first.
    flatbuffers::Verifier verifier(data.data(), size, FB_MAX_DEPTH, FB_MAX_TABLES);
    if (!PackageFormat::VerifyPackageBuffer(verifier)) {
        auto packageName = importedPackageName.empty() ? cjoPath : importedPackageName;
        if (packageName.empty()) {
            packageName = "unknown package";
        }
        auto producerVersion = ReadPackageVersionForDiagnostic(data);
        if (producerVersion.empty() || producerVersion == CANGJIE_VERSION) {
            diag.DiagnoseRefactor(
                DiagKindRefactor::module_loaded_ast_failed, DEFAULT_POSITION, id, packageName, CANGJIE_VERSION);
        } else {
            diag.DiagnoseRefactor(DiagKindRefactor::module_loaded_ast_failed_with_version, DEFAULT_POSITION, id,
                packageName, producerVersion, CANGJIE_VERSION);
        }
        return false;
    }
    return true;
}

bool ASTLoader::ASTLoaderImpl::CheckCjoVersion(bool diagnose)
{
    // 'package' must have been assigned by the caller right after VerifyForData succeeded.
    CJC_NULLPTR_CHECK(package);
    auto* cjoVer = package->cjoVersion();
    if (cjoVer == nullptr) {
        // A cjo without a cjo version is structurally valid (produced by a pre-versioning
        // compiler, or a malformed file that passed the Verifier). The cjo format version is
        // part of the contract; treat its absence as a mismatch so it is never silently
        // consumed as the current version.
        if (diagnose) {
            DiagnoseVersionMismatch();
        }
        return false;
    }
    auto compat = CheckCjoVersionCompat(cjoVer->major_num(), cjoVer->minor_num());
    if (compat == CjoVersionCompat::COMPATIBLE) {
        return true;
    }

    if (diagnose) {
        DiagnoseVersionMismatch();
    }
    return false;
}

void ASTLoader::ASTLoaderImpl::DiagnoseVersionMismatch()
{
    // Users do not perceive the internal cjo format version, so the diagnostic reports the
    // compiler versions instead: the cjo's own 'version' field records the cjc that produced
    // it; fall back to 'unknown' when that is absent too.
    auto producerVer = package->version() ? package->version()->str() : "unknown";
    auto fullPackageName = package->fullPkgName() ? package->fullPkgName()->str() : "unknown package name";
    std::string currentVer = CANGJIE_VERSION;
    diag.DiagnoseRefactor(DiagKindRefactor::module_version_not_identical, DEFAULT_POSITION, cjoPath, fullPackageName,
        producerVer, currentVer);
}

ASTLoader::CjoVersionTriplet ASTLoader::ASTLoaderImpl::GetCjoVersion(bool& hasVersion) const
{
    hasVersion = false;
    ASTLoader::CjoVersionTriplet result;
    // 'package' may be null if the caller asks before the header has been read. In that case the
    // cjo carries no version we can report; return the default {0,0,0} with hasVersion=false.
    if (package == nullptr) {
        return result;
    }
    auto* cjoVer = package->cjoVersion();
    if (cjoVer == nullptr) {
        return result;
    }
    hasVersion = true;
    result.major = cjoVer->major_num();
    result.minor = cjoVer->minor_num();
    result.patch = cjoVer->patch_num();
    return result;
}

// Private dependencies need not be present to import a library's public declarations.
// Inspect a discoverable CJO without registering its files, symbols or transitive imports.
std::vector<std::string> ASTLoader::ReadExplicitImports() const
{
    const auto& data = pImpl->data;
    if (data.size() < sizeof(flatbuffers::uoffset_t)) {
        return {};
    }
    flatbuffers::Verifier verifier(data.data(), data.size(), FB_MAX_DEPTH, FB_MAX_TABLES);
    if (!PackageFormat::VerifyPackageBuffer(verifier)) {
        return {};
    }
    auto pkg = PackageFormat::GetPackage(data.data());
    pImpl->package = pkg;
    if (!pkg->fullPkgName() || pkg->fullPkgName()->str() != pImpl->importedPackageName ||
        !pImpl->CheckCjoVersion(false) || !pkg->allFileImports()) {
        return {};
    }
    std::vector<std::string> imports;
    for (auto file : *pkg->allFileImports()) {
        if (!file->importSpecs()) {
            continue;
        }
        for (auto spec : *file->importSpecs()) {
            if (spec->isImplicitAdd() || !spec->identifier() || !spec->prefixPaths() || !spec->asIdentifier()) {
                continue;
            }
            ImportContent content;
            pImpl->LoadImportContent(content, *spec);
            imports.push_back(content.isDecl ? content.GetPrefixPath() : content.GetImportedPackageName());
        }
    }
    return imports;
}

std::string ASTLoader::LoadPackageDepInfo() const
{
    CJC_NULLPTR_CHECK(pImpl);
    return pImpl->LoadPackageDepInfo();
}

std::string ASTLoader::ASTLoaderImpl::LoadPackageDepInfo()
{
    if (!VerifyForData("ast")) {
        return "";
    }
    package = PackageFormat::GetPackage(data.data());
    if (!CheckCjoVersion()) {
        return "";
    }
    return package->pkgDepInfo()->str();
}

OwnedPtr<Package> ASTLoader::LoadPackageDependencies() const
{
    CJC_NULLPTR_CHECK(pImpl);
    return pImpl->LoadPackageDependencies();
}

OwnedPtr<Package> ASTLoader::ASTLoaderImpl::LoadPackageDependencies()
{
    if (!VerifyForData("ast")) {
        return {};
    }
    // Validate the cjo format version before deserializing any content. PreLoadImportedPackageNode
    // also assigns 'package', but we set it here first so the version check has access to it.
    package = PackageFormat::GetPackage(data.data());
    if (!CheckCjoVersion()) {
        return {};
    }
    return PreLoadImportedPackageNode();
}

// Deserialize common part of package into already existing Package node
bool ASTLoader::PreloadCommonPartOfPackage(AST::Package& pkg) const
{
    CJC_NULLPTR_CHECK(pImpl);
    pImpl->deserializingCommon = true;
    return pImpl->PreloadCommonPartOfPackage(pkg);
}

std::vector<OwnedPtr<ImportSpec>> ASTLoader::ASTLoaderImpl::LoadImportSpecs(const PackageFormat::Imports* imports)
{
    std::vector<OwnedPtr<ImportSpec>> importSpecsVec;
    auto importSpecs = imports->importSpecs();
    CJC_NULLPTR_CHECK(importSpecs);
    for (uoffset_t i = 0; i < importSpecs->size(); i++) {
        auto rawImportSpec = importSpecs->Get(i);
        OwnedPtr<ImportSpec> importSpec = MakeOwned<ImportSpec>();
        auto begin = rawImportSpec->begin();
        auto end = rawImportSpec->end();
        importSpec->begin = LoadPos(begin);
        importSpec->end = LoadPos(end);

        importSpec->EnableAttr(Attribute::IMPORTED);
        if (deserializingCommon) {
            importSpec->EnableAttr(Attribute::FROM_COMMON_PART);
        }
        // This is WA to pass checks, because attributes do not deserialized for ImportSpec
        bool compilerAdded = rawImportSpec->end()->line() == 0;
        if (compilerAdded) {
            importSpec->EnableAttr(Attribute::COMPILER_ADD);
        }
        // Restore the implicit-import marker persisted since CJO patch version 1.
        // Older CJOs have no such field and default to false.
        if (rawImportSpec->isImplicitAdd()) {
            importSpec->EnableAttr(Attribute::IMPLICIT_ADD);
        }
        auto [modifierKind, attr] = ACCESS_MODIFIER_RMAP.at(rawImportSpec->reExport());
        importSpec->modifier = MakeOwned<Modifier>(modifierKind, DEFAULT_POSITION);
        importSpec->EnableAttr(attr);

        LoadImportContent(importSpec->content, *rawImportSpec);
        LoadNodePos(*rawImportSpec, *importSpec);
        // By default, 'withImplicitExport()' will return true.
        importSpec->withImplicitExport = rawImportSpec->withImplicitExport();
        // When loading the ImportSpec, the default location is added to avoid reading the implicit additions of imports
        // in the old version cjo file (without IMPLICIT_ADD) that do not have location information.
        if (importSpec->TestAnyAttr(Attribute::IMPLICIT_ADD, Attribute::COMPILER_ADD) || importSpec->begin.IsZero()) {
            importSpec->begin = DEFAULT_POSITION;
            importSpec->end = DEFAULT_POSITION + 1;
        }
        importSpecsVec.emplace_back(std::move(importSpec));
    }
    return importSpecsVec;
}

void ASTLoader::LoadPackageDecls() const
{
    pImpl->LoadPackageDecls();
}

namespace {
// Direct attribute-bit test. The serialized attributes are a vector of 64-bit words: the word
// index is 'attr / 64' and the bit index is 'attr % 64'. This avoids materialising an
// AttributePack (one heap allocation per call) on the declaration-loading hot path.
bool HasRawAttribute(const flatbuffers::Vector<uint64_t>* rawAttrs, AST::Attribute attr)
{
    if (rawAttrs == nullptr) {
        return false;
    }
    const auto idx = static_cast<size_t>(attr);
    const auto wordIdx = idx / static_cast<size_t>(AST::ATTR_SIZE);
    const auto bitIdx = idx % static_cast<size_t>(AST::ATTR_SIZE);
    if (wordIdx >= rawAttrs->size()) {
        return false;
    }
    return ((rawAttrs->Get(static_cast<uoffset_t>(wordIdx)) >> bitIdx) & 1ULL) != 0;
}

// Intrinsic functions in std.core whose plain variant is gated by
// `@When[local_mode_api != "on"]`. The std is built once with local mode on, so its serialized
// bodies reference the local variants of these intrinsics; they must stay loadable for
// non-experimental consumers even though they carry the EXPERIMENT_ONLY marker.
// The exemption is limited to 'std.core' intrinsics: a declaration from another package that
// merely reuses one of the names must not bypass the filter.
bool IsAlwaysLoadExperimentOnlyIntrinsic(const PackageFormat::Decl& decl, const std::string& packageName)
{
    if (packageName != "std.core" || decl.identifier() == nullptr ||
        !HasRawAttribute(decl.attributes(), AST::Attribute::INTRINSIC)) {
        return false;
    }
    static const std::unordered_set<std::string> alwaysLoadIntrinsics = {
        "arraySize", "vectorCompare32", "intrinsicRefEq", "intrinsicRefEqRawArray"};
    return alwaysLoadIntrinsics.count(decl.identifier()->str()) > 0;
}
} // namespace


/** 'LoadPackageDependencies' must be called before this method. */
void ASTLoader::ASTLoaderImpl::LoadPackageDecls()
{
    CJC_ASSERT(curPackage && package);
    // Get toplevel decls.
    uoffset_t nDecls = package->allDecls()->size();
    for (uoffset_t i = 0; i < nDecls; i++) {
        // Only toplevel decls are loaded.
        if (package->allDecls()->Get(i)->isTopLevel()) {
            if (IgnoreDecl(i)) {
                continue;
            }
            // NOTE: FormattedIndex is vector offset plus 1.
            auto tmpDecl = LoadDecl(i + 1);
            if (!tmpDecl) {
                continue; // EXPERIMENT_ONLY declaration: not loaded without experimental features.
            }
            if (tmpDecl->TestAttr(Attribute::ALREADY_LOADED)) {
                tmpDecl->doNotExport = true;
            }
            auto fileID = tmpDecl->begin.fileID;
            if (auto found = idToFileMap.find(fileID); found != idToFileMap.end()) {
                tmpDecl->curFile = found->second;
            }
            CJC_NULLPTR_CHECK(tmpDecl->curFile);
            AddCurFile(*tmpDecl, tmpDecl->curFile); // Guarantees all sub-nodes have 'curFile'.
            if (tmpDecl->TestAttr(Attribute::GENERIC_INSTANTIATED)) {
                curPackage->genericInstantiatedDecls.emplace_back(std::move(tmpDecl));
                continue;
            }
            // In this branch, decl's 'curFile' nodes must exist in current package.
            CJC_ASSERT(tmpDecl->curFile->curPackage == curPackage);
            if (tmpDecl->IsExportedDecl() || tmpDecl->TestAttr(Attribute::FROM_COMMON_PART)) {
                tmpDecl->curFile->decls.emplace_back(std::move(tmpDecl));
            } else {
                tmpDecl->curFile->exportedInternalDecls.emplace_back(std::move(tmpDecl));
            }
        }
    }
    // Remove decls inside any generic decl.
    Utils::EraseIf(
        importNonGenericSrcFuncDecls, [](auto it) { return IsInDeclWithAttribute(*it, Attribute::GENERIC); });
    curPackage->srcImportedNonGenericDecls = importNonGenericSrcFuncDecls;
    // hasSourceImportedDecl true will trait as import package, but common part is not when compile specific
    if (!deserializingCommon) {
        curPackage->hasSourceImportedDecl = !allLoadedExprs.empty() || curPackage->TestAttr(Attribute::TOOL_ADD);
    }
    AddCurFile(*curPackage); // Guarantees all nodes have 'curFile'.
}

OwnedPtr<AST::File> ASTLoader::ASTLoaderImpl::CreateFileNode(
    Package& pkg, unsigned int fileId, std::vector<OwnedPtr<AST::ImportSpec>>&& imports)
{
    auto file = MakeOwned<File>();
    file->curFile = file.get();
    file->curPackage = &pkg;
    auto& source = sourceManager.GetSource(fileId);
    file->fileName = FileUtil::GetFileName(source.path);
    file->filePath = source.path;
    file->fileHash = source.fileHash;
    file->imports = std::move(imports);
    file->begin.fileID = fileId;
    idToFileMap.emplace(fileId, file.get());
    return file;
}

OwnedPtr<AST::Package> ASTLoader::ASTLoaderImpl::PreLoadImportedPackageNode()
{
    // Begin to parse the flatbuffer.
    CJC_NULLPTR_CHECK(package);
    // Imported package is PackageDecl Node.
    OwnedPtr<Package> packageNode = MakeOwned<Package>();
    packageNode->EnableAttr(Attribute::IMPORTED);
    curPackage = packageNode.get();
    // Module name and package name
    packageNode->fullPackageName = package->fullPkgName()->str();
    if (package->kind() == PackageFormat::PackageKind_Foreign) {
        packageNode->EnableAttr(Attribute::TOOL_ADD);
    } else if (package->kind() == PackageFormat::PackageKind_Mock) {
        packageNode->EnableAttr(Attribute::MOCK_SUPPORTED);
    }
    packageNode->isMacroPackage = package->kind() == PackageFormat::PackageKind_Macro;
    packageNode->accessible = ACCESS_LEVEL_RMAP.at(package->access());
    allTypes.resize(package->allTypes()->size(), nullptr);
    // Get all files in current package.
    auto fileSize = package->allFiles()->size();
    allFileIds.resize(fileSize);
    for (uoffset_t i = 0; i < fileSize; i++) {
        auto tmpFilePath = package->allFiles()->Get(i)->str();
        auto tmpFileId = sourceManager.AddSource(tmpFilePath, "", package->fullPkgName()->str());
        allFileIds[i] = tmpFileId;
        auto&& importInfos = LoadImportSpecs(package->allFileImports()->Get(i));
        packageNode->files.emplace_back(CreateFileNode(*packageNode, tmpFileId, std::move(importInfos)));
    }
    AddCurFile(*packageNode);
    uoffset_t nImports = package->imports()->size();
    for (uoffset_t i = 0; i < nImports; i++) {
        std::string importItem = package->imports()->Get(i)->str();
        importedFullPackageNames.emplace_back(importItem);
    }
    if (package->allDependentStdPkgs()) {
        uoffset_t nDepStdPkgs = package->allDependentStdPkgs()->size();
        for (uoffset_t i = 0; i < nDepStdPkgs; i++) {
            std::string depStdPkg = package->allDependentStdPkgs()->Get(i)->str();
            packageNode->AddDependentStdPkg(depStdPkg);
        }
    }
    return packageNode;
}

void ASTLoader::ASTLoaderImpl::LoadImportContent(ImportContent& content, const PackageFormat::ImportSpec& is) const
{
    content.kind = !is.asIdentifier()->string_view().empty() ? ImportKind::IMPORT_ALIAS
        : is.identifier()->string_view() == "*"              ? ImportKind::IMPORT_ALL
                                                             : ImportKind::IMPORT_SINGLE;
    content.prefixPaths.reserve(is.prefixPaths()->size());
    for (const auto& path : *is.prefixPaths()) {
        content.prefixPaths.emplace_back(path->str());
    }
    for (size_t i = 0; i < content.prefixPaths.size(); ++i) {
        content.prefixPoses.emplace_back(DEFAULT_POSITION);
        content.prefixDotPoses.emplace_back(DEFAULT_POSITION);
    }
    content.hasDoubleColon = is.hasDoubleColon();
    content.identifier = is.identifier()->str();
    content.identifier.SetPos(DEFAULT_POSITION, DEFAULT_POSITION);
    content.asPos = DEFAULT_POSITION;
    if (content.kind == ImportKind::IMPORT_ALIAS) {
        content.aliasName = is.asIdentifier()->str();
        content.aliasName.SetPos(DEFAULT_POSITION, DEFAULT_POSITION);
    }
    content.begin = DEFAULT_POSITION;
    content.end = DEFAULT_POSITION;
    content.isDecl = is.isDecl();
}

Position ASTLoader::ASTLoaderImpl::LoadPos(const PackageFormat::Position* posObj)
{
    CJC_NULLPTR_CHECK(posObj);
    auto fileIndex = posObj->file();
    auto pkgIndex = posObj->pkgId();
    auto line = posObj->line();
    auto column = posObj->column();
    unsigned int fileId = 0;
    // When 'pkgIndex' is default, it means the file is from current package.
    if (pkgIndex == INVALID_FORMAT_INDEX) {
        // NOTE: current package's 'fileIndex' is vector offset plus 1.
        fileId = (fileIndex == INVALID_FORMAT_INDEX) ? 0 : allFileIds.at(static_cast<unsigned long>(fileIndex - 1));
    } else {
        // file is from other package.
        // NOTE: other package's 'pkgIndex' is vector offset plus 1.
        CJC_ASSERT(pkgIndex - 1 < importedFullPackageNames.size());
        std::string fullPackageName = importedFullPackageNames.at(pkgIndex - 1);
        // Macro-expanded declarations can refer to their own package by name (see SaveDecl in ASTWriter).
        // During common-part loading, that name resolves to the specific package, which has different files.
        if (deserializingCommon && fullPackageName == package->fullPkgName()->str()) {
            CJC_ASSERT(fileIndex < allFileIds.size());
            fileId = allFileIds.at(static_cast<unsigned long>(fileIndex));
            return {fileId, static_cast<int>(line), static_cast<int>(column)};
        }
        if (auto pd = cjoManager.GetPackageDecl(fullPackageName)) {
            CJC_ASSERT(fileIndex < pd->srcPackage->files.size());
            fileId = pd->srcPackage->files[fileIndex]->begin.fileID;
            idToFileMap.emplace(fileId, pd->srcPackage->files[fileIndex].get());
        }
    }

    return {fileId, static_cast<int>(line), static_cast<int>(column)};
}

void ASTLoader::ASTLoaderImpl::AddDeclToImportedPackage(Decl& decl)
{
    if (decl.astKind == ASTKind::EXTEND_DECL) {
        return; // ExtendDecl will never be referenced.
    }
    // NOTE: only exactly one 'ASTLoader' will write 'exportIdDeclMap' with given 'importedPackageName'.
    //       So following process will not exist racing condition in multithreading.
    auto& exportId = decl.exportId;
    auto exportIdDeclMap = cjoManager.GetExportIdDeclMap(importedPackageName);
    // Current loading package must existed in 'packageMap'.
    CJC_NULLPTR_CHECK(exportIdDeclMap);
    if (exportId.empty()) {
        exportIdDeclMap->emplace(decl.identifier, &decl);
        return;
    }
    auto it1 = exportIdDeclMap->find(exportId);
    // will be added if declaration appears first time
    bool needAdd = it1 == exportIdDeclMap->end();
    if (!needAdd) {
        // NOTE: when 'importSrcCode' is disabled, the imported ast cannot to be used for code generation,
        //       this kind of situation is for LSP usage now, so the duplication error can be ignored.
        bool reportError = (it1->second != &decl) && importSrcCode;
        reportError = reportError && !isChirNow;
        if (decl.TestAttr(Attribute::FROM_COMMON_PART)) {
            reportError = false;
            //       A
            //     /  \
            //    B    C
            //    \   /
            //      D
            // Declaration defined in A source set was added in B.cjo and C.cjo,
            // so when compiling child source set D it can be duplicated, it's not an error.

            if (DeclaredInDifferentFiles(decl, *it1->second)) {
                // If declaration `foo` was added in B and in C source sets,
                // then it can be not an error at all if `foo` is common/specific,
                // Or an error if it's non-CJMP declaration, but it's not an export error,
                // It need to be checked later when semantic checking.
                needAdd = true;
            } else {
                decl.EnableAttr(Attribute::ALREADY_LOADED);
            }
        }
        if (reportError) {
            InternalError("Found same exportID when import a package.");
        }
    }

    if (needAdd) {
        exportIdDeclMap->emplace(exportId, &decl);
    }
}

/**
 * @brief Convert fb optimization level enum to the GlobalOptions' enum
 */
GlobalOptions::OptimizationLevel ASTLoader::ASTLoaderImpl::LoadOptimizationLevel(
    const PackageFormat::CompilationOptions& options)
{
    using L = GlobalOptions::OptimizationLevel;
    using CJO = PackageFormat::OptimizationLevel;
    switch (options.optimization_level()) {
        case CJO::OptimizationLevel_O0:
            return L::O0;
        case CJO::OptimizationLevel_O1:
            return L::O1;
        case CJO::OptimizationLevel_O2:
            return L::O2;
        case CJO::OptimizationLevel_O3:
            return L::O3;
        case CJO::OptimizationLevel_Os:
            return L::Os;
        case CJO::OptimizationLevel_Oz:
            return L::Oz;
        default:
            InternalError("Unexpected optimization level");
    }
    return L::O0;
}

/**
 * Get decl pointer according to packageIndex and declIndex.
 * NOTE: This function should only be used during 'LoadRef' stage that all decls are loaded.
 */
Ptr<Decl> ASTLoader::ASTLoaderImpl::GetDeclFromIndex(const PackageFormat::FullId* fullId)
{
    // New field of FullId type, it may be empty when read old version cjo.
    if (!fullId) {
        return nullptr;
    }
    auto pkgIndex = fullId->pkgId();
    if (pkgIndex == INVALID_PACKAGE_INDEX) {
        return nullptr;
    }

    if (pkgIndex == PKG_REFERENCE_INDEX) {
        // When index is 'PKG_REFERENCE_INDEX' the 'decl' is referenced full package name.
        return cjoManager.GetPackageDecl(fullId->decl()->str());
    } else if (pkgIndex == CURRENT_PKG_INDEX) {
        // NOTE: for incremental loading case, the decl may not exist in cache.
        auto found = allLoadedDecls.find(fullId->index());
        return found != allLoadedDecls.end() ? found->second : nullptr;
    }
    std::string fullPackageName = importedFullPackageNames.at(static_cast<unsigned>(pkgIndex));
    // Get decl from imported packages.
    auto exportIdDeclMap = cjoManager.GetExportIdDeclMap(fullPackageName);
    auto exportId = fullId->decl()->str();
    if (exportIdDeclMap != nullptr) {
        auto it1 = exportIdDeclMap->find(exportId);
        if (it1 != exportIdDeclMap->end()) {
            return it1->second;
        }
    }
    if (cjoManager.GetPackageDecl(fullPackageName) == nullptr && !isLoadCache) {
        diag.DiagnoseRefactor(
            DiagKindRefactor::package_invalid_cjo_dependency, DEFAULT_POSITION, importedPackageName, fullPackageName);
    }
    return nullptr;
}

/** Start of loading AST Nodes */
OwnedPtr<Generic> ASTLoader::ASTLoaderImpl::LoadGeneric(Decl& decl, const PackageFormat::Generic* generic)
{
    if (generic == nullptr) {
        return {};
    }
    CJC_NULLPTR_CHECK(generic->typeParameters());
    auto genericNode = MakeOwned<Generic>();
    uoffset_t length = static_cast<uoffset_t>(generic->typeParameters()->size());
    for (uoffset_t i = 0; i < length; i++) {
        auto index = generic->typeParameters()->Get(i);
        auto gpd = LoadDecl<GenericParamDecl>(index);
        CJC_NULLPTR_CHECK(gpd);
        gpd->outerDecl = &decl;
        genericNode->typeParameters.emplace_back(std::move(gpd));
    }
    return genericNode;
}

void ASTLoader::ASTLoaderImpl::LoadDeclBasicInfo(const PackageFormat::Decl& decl, Decl& astDecl)
{
    astDecl.identifier = decl.identifier()->str();
    astDecl.exportId = decl.exportId()->str();
    astDecl.mangledName = decl.mangledName()->str();
    astDecl.fullPackageName = decl.fullPkgName()->str();
    astDecl.moduleName = package->moduleName()->str();
    auto pos = LoadPos(decl.identifierPos());
    auto endPos = pos;
    if (pos != INVALID_POSITION && pos != DEFAULT_POSITION) {
        endPos = endPos + astDecl.identifier.Val().size();
    }
    astDecl.identifier.SetPos(pos, endPos);
    astDecl.CopyAttrs(GetAttributes(decl));
    if (!astDecl.TestAttr(Attribute::FROM_COMMON_PART) || !deserializingCommon) {
        astDecl.EnableAttr(Attribute::IMPORTED);
    }
    // Position is loaded in 'CreateAndLoadBasicInfo'.
    // Load mangle and hash for incremental compilation.
    astDecl.rawMangleName = decl.mangledBeforeSema()->str();
    CJC_NULLPTR_CHECK(decl.hash());
    astDecl.hash.instVar = decl.hash()->instVar();
    astDecl.hash.virt = decl.hash()->virt();
    astDecl.hash.sig = decl.hash()->sig();
    astDecl.hash.srcUse = decl.hash()->srcUse();
    astDecl.hash.bodyHash = decl.hash()->bodyHash();
    if (auto fullId = decl.genericDecl()) {
        astDecl.genericDecl = GetDeclFromIndex(fullId);
    }

    LoadDeclAnnotations(decl, astDecl);
}

void ASTLoader::ASTLoaderImpl::LoadDeclAnnotations(const PackageFormat::Decl& decl, Decl& astDecl)
{
    astDecl.DisableAttr(Attribute::ARKTS);
    // The annotations vector is optional in the schema; a cjo without it carries
    // no annotation records to restore.
    if (decl.annotations() == nullptr) {
        return;
    }
    uoffset_t length = static_cast<uoffset_t>(decl.annotations()->size());
    for (uoffset_t i = 0; i < length; i++) {
        auto rawAnno = decl.annotations()->Get(i);
        if (rawAnno == nullptr) {
            continue;
        }
        // Parameterless records need only a marker. Restore option-bearing metadata
        // as builtin nodes without resolving an annotation declaration or constructor.
        if (rawAnno->kind() == PackageFormat::AnnoKind_ArkTS) {
            astDecl.EnableAttr(Attribute::ARKTS);
            if (rawAnno->args() == nullptr || rawAnno->args()->size() == 0) {
                continue;
            }
        }
        if (rawAnno->kind() == PackageFormat::AnnoKind_HasThis) {
            // The annotation record is also the carrier of the ThisT contract
            // across the package boundary; the attribute lets later stages
            // recognize a prepared wrapper without scanning annotations.
            astDecl.EnableAttr(Attribute::ARKTS_HAS_THIS);
        }
        auto anno = LoadAnnotation(*rawAnno);
        if (anno == nullptr) {
            // The malformed record was refused with a diagnostic; keep loading the
            // decl without it instead of trusting a half-read annotation.
            continue;
        }
        if (rawAnno->kind() == PackageFormat::AnnoKind_Annotation) {
            if (auto info = decl.info_as_ClassInfo()) {
                anno->runtimeVisible = info->runtimeVisible();
            }
        }
        astDecl.annotations.emplace_back(std::move(anno));
    }
}

void ASTLoader::ASTLoaderImpl::DiagnoseUnreadableAnnotation()
{
    diag.DiagnoseRefactor(DiagKindRefactor::package_unsupported_load, DEFAULT_POSITION, "annotation");
}

OwnedPtr<Annotation> ASTLoader::ASTLoaderImpl::LoadAnnotation(const PackageFormat::Anno& rawAnno)
{
    auto kind = DecodeAnnotationKind(rawAnno.kind());
    if (!kind) {
        // A kind this compiler does not model cannot be interpreted; refuse the
        // record instead of aborting the compiler on a malformed cjo.
        DiagnoseUnreadableAnnotation();
        return nullptr;
    }
    auto annotation = MakeOwned<Annotation>();
    annotation->kind = *kind;
    if (rawAnno.kind() == PackageFormat::AnnoKind_TestRegistration) {
        annotation->attrs.emplace_back(TokenKind::IDENTIFIER, "TEST_REGISTER");
    }
    if (rawAnno.kind() == PackageFormat::AnnoKind_Custom) {
        annotation->isCompileTimeVisible = true;
    }
    if (rawAnno.identifier() == nullptr) {
        DiagnoseUnreadableAnnotation();
        return nullptr;
    }
    annotation->identifier = rawAnno.identifier()->str();
    // 'args' is optional in the schema; the writer always stores a vector (possibly
    // empty), so a missing vector means the record cannot be reconstructed.
    if (rawAnno.args() == nullptr) {
        DiagnoseUnreadableAnnotation();
        return nullptr;
    }
    auto args = LoadAnnotationArgs(rawAnno);
    if (!args) {
        return nullptr;
    }
    for (auto&& arg : *args) {
        annotation->args.emplace_back(std::move(arg));
    }

    return annotation;
}

std::optional<std::vector<OwnedPtr<FuncArg>>> ASTLoader::ASTLoaderImpl::LoadAnnotationArgs(
    const PackageFormat::Anno& rawAnno)
{
    std::vector<OwnedPtr<FuncArg>> args;

    for (const auto& rawArg : *rawAnno.args()) {
        // Every field of an AnnoArg is optional in the schema; a record with an
        // unnamed or expression-less argument cannot be rebuilt.
        if (rawArg == nullptr || rawArg->name() == nullptr) {
            DiagnoseUnreadableAnnotation();
            return std::nullopt;
        }
        auto arg = MakeOwned<FuncArg>();
        arg->name = rawArg->name()->str();
        // The stored expression index is a vector offset plus one: zero means
        // absent, anything past the expression table is out of bounds. Both make
        // the argument unreadable, so refuse the record instead of indexing.
        auto exprIndex = rawArg->expr();
        if (exprIndex == INVALID_FORMAT_INDEX || package->allExprs() == nullptr ||
            exprIndex > package->allExprs()->size()) {
            DiagnoseUnreadableAnnotation();
            return std::nullopt;
        }
        arg->expr = LoadExpr(exprIndex);
        if (arg->expr == nullptr) {
            DiagnoseUnreadableAnnotation();
            return std::nullopt;
        }
        if (rawAnno.kind() != PackageFormat::AnnoKind_Annotation && arg->expr->astKind != ASTKind::LIT_CONST_EXPR) {
            // Only literal arguments can cross the package boundary; a record that
            // carries anything else is refused, not fatal.
            DiagnoseUnreadableAnnotation();
            return std::nullopt;
        }
        args.emplace_back(std::move(arg));
    }
    return args;
}

OwnedPtr<Decl> ASTLoader::ASTLoaderImpl::LoadVarDecl(const PackageFormat::Decl& decl, int64_t declIndex)
{
    auto varDecl = CreateAndLoadBasicInfo<VarDecl>(decl, declIndex);
    auto info = decl.info_as_VarInfo();
    CJC_NULLPTR_CHECK(info);
    varDecl->isVar = info->isVar();
    varDecl->isMemberParam = info->isMemberParam();
    varDecl->isConst = info->isConst();
    if (info->demode()) {
        varDecl->modifiers.emplace(TokenKind::DEMODE, DEFAULT_POSITION);
    }
    LoadDeclBasicInfo(decl, *varDecl);
    if ((importSrcCode && !varDecl->TestAttr(AST::Attribute::COMMON)) || deserializingCommon) {
        varDecl->initializer = LoadExpr(info->initializer());
    }
    if (varDecl->initializer && IsGlobalOrMember(*varDecl)) {
        // Only collect global and member decls.
        importNonGenericSrcFuncDecls.emplace_back(varDecl.get());
        varDecl->EnableAttr(Attribute::SRC_IMPORTED);
    }
    if (IsGlobalOrMember(*varDecl)) {
        // Global or member variable may be referenced by other package.
        AddDeclToImportedPackage(*varDecl);
    }
    return varDecl;
}

OwnedPtr<Decl> ASTLoader::ASTLoaderImpl::LoadVarWithPatternDecl(const PackageFormat::Decl& decl, int64_t declIndex)
{
    auto vpd = CreateAndLoadBasicInfo<VarWithPatternDecl>(decl, declIndex);
    auto info = decl.info_as_VarWithPatternInfo();
    CJC_NULLPTR_CHECK(info);
    vpd->isVar = info->isVar();
    vpd->isConst = info->isConst();
    LoadDeclBasicInfo(decl, *vpd);
    vpd->initializer = LoadExpr(info->initializer());
    vpd->irrefutablePattern = LoadPattern(*info->irrefutablePattern());
    return vpd;
}

OwnedPtr<Decl> ASTLoader::ASTLoaderImpl::LoadPropDecl(const PackageFormat::Decl& decl, int64_t declIndex)
{
    auto propDecl = CreateAndLoadBasicInfo<PropDecl>(decl, declIndex);
    auto info = decl.info_as_PropInfo();
    CJC_NULLPTR_CHECK(info);
    propDecl->isVar = info->isMutable();
    LoadDeclBasicInfo(decl, *propDecl);
    // setters and getters
    auto length = static_cast<uoffset_t>(info->setters()->size());
    for (uoffset_t i = 0; i < length; i++) {
        auto index = info->setters()->Get(i);
        auto setter = LoadDecl<FuncDecl>(index);
        CJC_NULLPTR_CHECK(setter);
        propDecl->setters.emplace_back(std::move(setter));
    }
    length = static_cast<uoffset_t>(info->getters()->size());
    for (uoffset_t i = 0; i < length; i++) {
        auto index = info->getters()->Get(i);
        auto getter = LoadDecl<FuncDecl>(index);
        CJC_NULLPTR_CHECK(getter);
        propDecl->getters.emplace_back(std::move(getter));
    }
    return propDecl;
}

OwnedPtr<FuncParamList> ASTLoader::ASTLoaderImpl::LoadFuncParamList(const PackageFormat::FuncParamList* funcParamList)
{
    auto ret = MakeOwned<FuncParamList>();
    if (funcParamList == nullptr) {
        return ret;
    }
    uoffset_t length = static_cast<uoffset_t>(funcParamList->params()->size());
    for (uoffset_t i = 0; i < length; i++) {
        auto index = funcParamList->params()->Get(i);
        auto param = LoadDecl<FuncParam>(index);
        CJC_NULLPTR_CHECK(param);
        index = funcParamList->desugars()->Get(i);
        if (index != INVALID_FORMAT_INDEX) {
            param->desugarDecl = LoadDecl<FuncDecl>(index);
            CJC_NULLPTR_CHECK(param->desugarDecl);
        }
        ret->params.emplace_back(std::move(param));
    }
    if (funcParamList->thisParam() != INVALID_FORMAT_INDEX) {
        ret->thisParam = LoadDecl<ThisParam>(funcParamList->thisParam());
        CJC_NULLPTR_CHECK(ret->thisParam);
    }
    return ret;
};

OwnedPtr<Decl> ASTLoader::ASTLoaderImpl::LoadFuncParam(const PackageFormat::Decl& decl, int64_t declIndex)
{
    auto funcParam = CreateAndLoadBasicInfo<FuncParam>(decl, declIndex);
    LoadDeclBasicInfo(decl, *funcParam);
    auto info = decl.info_as_ParamInfo();
    CJC_NULLPTR_CHECK(info);
    funcParam->isNamedParam = info->isNamedParam();
    funcParam->isMemberParam = info->isMemberParam();
    funcParam->assignment = LoadExpr(info->defaultVal());
    return funcParam;
}

OwnedPtr<AST::Decl> ASTLoader::ASTLoaderImpl::LoadThisParam(const PackageFormat::Decl& decl, int64_t declIndex)
{
    auto tp = CreateAndLoadBasicInfo<ThisParam>(decl, declIndex);
    LoadDeclBasicInfo(decl, *tp);
    return tp;
}

void ASTLoader::ASTLoaderImpl::LoadFuncDeclAdvancedInfo(const PackageFormat::Decl& decl, FuncDecl& funcDecl)
{
    auto info = decl.info_as_FuncInfo();
    CJC_NULLPTR_CHECK(info);
    funcDecl.overflowStrategy = STRATEGY_RMAP.at(info->overflowPolicy());
    funcDecl.isInline = info->isInline() && cjoManager.GetCanInline();
    funcDecl.isFastNative = info->isFastNative();
    funcDecl.isConst = info->isConst();
    funcDecl.op = OP_KIND_RMAP.at(info->op()); // TokenKind op of operator overload function.
    if (info->isExclave()) {
        funcDecl.modifiers.emplace(TokenKind::EXCLAVE, DEFAULT_POSITION);
    }
    auto& annos = funcDecl.annotations;
    funcDecl.isFrozen = Utils::In(annos, [](const auto& anno) { return anno->kind == AnnotationKind::FROZEN; });
    CJC_NULLPTR_CHECK(info->funcBody());
    funcDecl.funcBody = LoadFuncBody(*info->funcBody(), funcDecl.isInline);
    auto& funcBody = funcDecl.funcBody;
    funcBody->funcDecl = &funcDecl;
    funcBody->generic = LoadGeneric(funcDecl, decl.generic());
    // If 'funcBody->body' means funcBody implementation is loaded.
    if (importSrcCode && funcBody->body) {
        if (!funcBody->generic && IsGlobalOrMember(funcDecl)) {
            importNonGenericSrcFuncDecls.emplace_back(&funcDecl); // Only collect global and member decls.
        }
        funcDecl.EnableAttr(Attribute::SRC_IMPORTED);
    }
    SetOuterFunctionDecl(funcDecl);
    if (funcDecl.funcBody->paramLists.empty()) { // For LSP usage, this may be empty.
        return;
    }
    // Update param functions' references.
    for (auto& param : funcDecl.funcBody->paramLists[0]->params) {
        if (!param->desugarDecl) {
            continue;
        }
        param->desugarDecl->ownerFunc = &funcDecl;
        param->desugarDecl->isFrozen = funcDecl.isFrozen;
        // If owner function is non-generic global/member function, collecting source imported param function.
        bool needCollect = importSrcCode && !funcDecl.TestAttr(Attribute::GENERIC) && IsGlobalOrMember(funcDecl) &&
            param->desugarDecl->funcBody->body;
        if (needCollect) {
            (void)importNonGenericSrcFuncDecls.emplace_back(param->desugarDecl.get());
        }
    }
}

void ASTLoader::ASTLoaderImpl::LoadEnumDeclAdvancedInfo(const PackageFormat::Decl& decl, EnumDecl& enumDecl)
{
    auto info = decl.info_as_EnumInfo();
    CJC_NULLPTR_CHECK(info);
    enumDecl.hasArguments = info->hasArguments();
    enumDecl.hasEllipsis = info->nonExhaustive();
    if (enumDecl.hasEllipsis) {
        enumDecl.ellipsisPos = LoadPos(info->ellipsisPos());
    }
    // Body.
    auto length = info->body()->size();
    for (uint32_t i = 0; i < length; i++) {
        auto index = static_cast<FormattedIndex>(info->body()->Get(i));
        auto d = LoadDecl(index);
        if (!d) {
            continue; // EXPERIMENT_ONLY member: not loaded without experimental features.
        }
        SetOuterDeclForMemberDecl(*d, enumDecl);
        if (d->TestAttr(Attribute::ENUM_CONSTRUCTOR)) {
            enumDecl.constructors.emplace_back(std::move(d));
        } else {
            enumDecl.members.emplace_back(std::move(d));
        }
    }
}

static void LoadAnnoTargets(const PackageFormat::ClassInfo& info, Annotation& anno)
{
    auto anno1 = info.annoTargets();
    constexpr AnnotationTargetT allTargetsEnabled{0xffff};
    constexpr unsigned char allTargetsSerialised{0xff};
    if (anno1 == allTargetsSerialised) {
        anno.target = allTargetsEnabled;
        return;
    }
    auto anno2 = info.annoTargets2();
    constexpr unsigned anno1Bits = CHAR_BIT - 1;
    anno.target = static_cast<AnnotationTargetT>(static_cast<AnnotationTargetT>(anno2) << anno1Bits) | anno1;
}

void ASTLoader::ASTLoaderImpl::LoadInheritableDeclAdvancedInfo(const PackageFormat::Decl& decl, InheritableDecl& id)
{
    auto& members = id.GetMemberDecls();
    if (id.TestAttr(Attribute::IS_ANNOTATION)) {
        auto info = decl.info_as_ClassInfo();
        CJC_NULLPTR_CHECK(info);
        if (info->annoTargets() || info->annoTargets2()) {
            auto ann = MakeOwned<Annotation>();
            ann->kind = AnnotationKind::ANNOTATION;
            LoadAnnoTargets(*info, *ann);
            ann->runtimeVisible = info->runtimeVisible();
            (void)id.annotations.emplace_back(std::move(ann));
        }
    }
    auto body = id.astKind == ASTKind::CLASS_DECL ? decl.info_as_ClassInfo()->body()
        : id.astKind == ASTKind::INTERFACE_DECL   ? decl.info_as_InterfaceInfo()->body()
        : id.astKind == ASTKind::ENUM_DECL        ? decl.info_as_EnumInfo()->body()
        : id.astKind == ASTKind::STRUCT_DECL      ? decl.info_as_StructInfo()->body()
        : id.astKind == ASTKind::EXTEND_DECL      ? decl.info_as_ExtendInfo()->body()
                                                  : nullptr;
    CJC_NULLPTR_CHECK(body);
    for (uoffset_t i = 0; i < body->size(); i++) {
        auto index = body->Get(i);
        auto member = LoadDecl(index);
        if (!member) {
            continue; // EXPERIMENT_ONLY member: not loaded without experimental features.
        }
        SetOuterDeclForMemberDecl(*member, id);
        members.emplace_back(std::move(member));
    }
}

template <typename DeclT>
OwnedPtr<Decl> ASTLoader::ASTLoaderImpl::LoadNominalDecl(const PackageFormat::Decl& decl, int64_t declIndex)
{
    auto astDecl = CreateAndLoadBasicInfo<DeclT>(decl, declIndex);
    SetDeclBody(*astDecl);
    LoadDeclBasicInfo(decl, *astDecl);
    AddDeclToImportedPackage(*astDecl);

    // Load unique information for different types.
    if constexpr (std::is_same_v<DeclT, EnumDecl>) {
        LoadEnumDeclAdvancedInfo(decl, *astDecl);
    } else if constexpr (std::is_same_v<DeclT, FuncDecl>) {
        LoadFuncDeclAdvancedInfo(decl, *astDecl);
    } else {
        LoadInheritableDeclAdvancedInfo(decl, *astDecl);
    }
    if constexpr (std::is_base_of<InheritableDecl, DeclT>::value) {
        astDecl->generic = LoadGeneric(*astDecl, decl.generic());
    }
    return astDecl;
}

OwnedPtr<Decl> ASTLoader::ASTLoaderImpl::LoadTypeAliasDecl(const PackageFormat::Decl& decl, int64_t declIndex)
{
    auto tad = CreateAndLoadBasicInfo<TypeAliasDecl>(decl, declIndex);
    LoadDeclBasicInfo(decl, *tad);
    AddDeclToImportedPackage(*tad);
    tad->generic = LoadGeneric(*tad, decl.generic());
    return tad;
}

OwnedPtr<Decl> ASTLoader::ASTLoaderImpl::LoadBuiltInDecl(const PackageFormat::Decl& decl, int64_t declIndex)
{
    auto info = decl.info_as_BuiltInInfo();
    CJC_NULLPTR_CHECK(info);
    auto bid = CreateAndLoadBasicInfo<BuiltInDecl>(decl, declIndex, BUILTIN_TYPE_RMAP.at(info->builtInType()));
    LoadDeclBasicInfo(decl, *bid);
    AddDeclToImportedPackage(*bid);
    bid->generic = LoadGeneric(*bid, decl.generic());
    Ptr<File> fileForBid = nullptr;
    if (auto found = idToFileMap.find(bid->begin.fileID); found != idToFileMap.end()) {
        fileForBid = found->second;
    }
    CJC_NULLPTR_CHECK(fileForBid);
    bid->curFile = fileForBid;
    auto& members = bid->GetMemberDecls();
    auto memberBody = info->body();
    if (memberBody != nullptr && memberBody->size() != 0) {
        for (uoffset_t i = 0; i < memberBody->size(); i++) {
            auto index = memberBody->Get(i);
            auto member = LoadDecl(index);
            if (!member) {
                continue; // EXPERIMENT_ONLY member: not loaded without experimental features.
            }
            SetOuterDeclForMemberDecl(*member, *bid);
            members.emplace_back(std::move(member));
        }
    }
    return bid;
}

OwnedPtr<Decl> ASTLoader::ASTLoaderImpl::LoadGenericParamDecl(const PackageFormat::Decl& decl, int64_t declIndex)
{
    auto gpd = CreateAndLoadBasicInfo<GenericParamDecl>(decl, declIndex);
    LoadDeclBasicInfo(decl, *gpd);
    if (!gpd->exportId.empty()) {
        // Only add reference for the decl which have valid export id.
        AddDeclToImportedPackage(*gpd);
    }
    return gpd;
}

OwnedPtr<Decl> ASTLoader::ASTLoaderImpl::LoadInvalidDecl(const PackageFormat::Decl& decl)
{
    diag.DiagnoseRefactor(DiagKindRefactor::package_unsupported_load, DEFAULT_POSITION, "declaration");
    auto invalidDecl = MakeOwned<InvalidDecl>(INVALID_POSITION);
    LoadDeclBasicInfo(decl, *invalidDecl);
    LoadNodePos(decl, *invalidDecl);
    return invalidDecl;
}

// Load Decl from saved binary according to different decl kind. It should be noted that the load order should be
// exactly the same as the save order, which is important to reproduce the ty vector. Always add to decl pointer to
// loaded decls once the decl is created.
template OwnedPtr<VarDecl> ASTLoader::ASTLoaderImpl::LoadDecl(FormattedIndex declIndex); // For expr loading.
template <typename DeclT> OwnedPtr<DeclT> ASTLoader::ASTLoaderImpl::LoadDecl(FormattedIndex declIndex)
{
    auto decl = GetFormatDeclByIndex(declIndex);
    // A declaration marked EXPERIMENT_ONLY is not loaded unless experimental features are
    // enabled downstream ('--experimental'). The marker and this filter are scoped to the
    // standard library and its extension modules: the gated condition is user-definable, so a
    // package outside std/stdx must keep its declarations importable regardless of the marker.
    // Intrinsic functions the std's serialized bodies depend on stay loadable (see
    // IsAlwaysLoadExperimentOnlyIntrinsic). The marker is only set on package-level declarations
    // and type members (see ConditionalCompilation), so the call sites that must handle a null
    // return are the package/type-member loaders.
    const auto packageName = package->fullPkgName() ? package->fullPkgName()->str() : std::string{};
    // The module name is the first segment of the full package name; GetRootPackageName keeps
    // the trailing dot for non-root packages.
    const auto rootPackageName = Cangjie::Utils::GetRootPackageName(packageName);
    const bool fromStdOrStdx = rootPackageName == "std" || rootPackageName == "std." ||
        rootPackageName == "stdx" || rootPackageName == "stdx.";
    if (!opts.experimentalMode && fromStdOrStdx &&
        HasRawAttribute(decl->attributes(), Attribute::EXPERIMENT_ONLY) &&
        !IsAlwaysLoadExperimentOnlyIntrinsic(*decl, packageName)) {
        return nullptr;
    }
    OwnedPtr<Decl> ret;
    auto foundHandler = declLoaderMap.find(decl->kind());
    if (foundHandler != declLoaderMap.end()) {
        ret = foundHandler->second(this, *decl, declIndex);
    } else {
        ret = LoadInvalidDecl(*decl);
    }
    // Caller guarantees casting type is matched.
    return OwnedPtr<DeclT>(StaticCast<DeclT*>(ret.release()));
}
