// A single GLVM translation in a clean process. The renderer plugin and its LLVM must match.
#include "GLCoreIRProtocol.h"
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <dlfcn.h>
#include <string>
#include <sys/resource.h>
#include <vector>

namespace {
constexpr char plugin[] =
    "/System/Library/Extensions/AppleMetalOpenGLRenderer.bundle/Contents/PlugIns/libGLDPlugin32023.dylib";
constexpr char glvm[] = "/System/Library/Frameworks/OpenGL.framework/Libraries/libGLVMPlugin32023.dylib";
constexpr char llvm[] =
    "/System/Library/PrivateFrameworks/GPUCompiler.framework/Versions/32023/Libraries/libLLVM.dylib";

int refuse(const char *reason) {
    fprintf(stderr, "NAM GL compiler: %s\n", reason);
    return 1;
}

// APIs exported by the OS shader compiler. No LLVM object crosses the process boundary.
extern "C" {
void *LLVMGetFirstFunction(void *);
void *LLVMGetNextFunction(void *);
int LLVMIsDeclaration(void *);
void *LLVMGetFirstUse(void *);
const char *LLVMGetValueName2(void *, size_t *);
void *LLVMCreateMemoryBufferWithMemoryRangeCopy(const char *, size_t, const char *);
int LLVMParseBitcodeInContext2(void *, void *, void **);
void *LLVMGetFirstNamedMetadata(void *);
void LLVMSetLinkage(void *, unsigned);
unsigned LLVMGetLinkage(void *);
int LLVMLinkModules2(void *, void *);
void LLVMAddGlobalDCEPass(void *);
void LLVMGetNamedMetadataOperands(void *, const char *, void **);
unsigned LLVMGetMDNodeNumOperands(void *);
void LLVMGetMDNodeOperands(void *, void **);
const char *LLVMGetMDString(void *, unsigned *);
void *LLVMIsAMDString(void *);
void *LLVMIsAMDNode(void *);
void *LLVMIsAConstantInt(void *);
unsigned long long LLVMConstIntGetZExtValue(void *);
void *LLVMContextCreate();
void oglCodeGenServiceInitialize();
void *oglCodeGenServiceGenerateIR(void *, const void *, size_t);
void *oglCodeGenServiceGenerateIRWithPluginDataAndPluginReturnData(void *, const void *, size_t, const void *,
                                                                   size_t, void **, size_t *);
unsigned LLVMGetNamedMetadataNumOperands(void *, const char *);
void *LLVMGetNamedFunction(void *, const char *);
void LLVMSetValueName2(void *, const char *, size_t);
void *LLVMWriteBitcodeToMemoryBuffer(void *);
size_t LLVMGetBufferSize(void *);
const char *LLVMGetBufferStart(void *);
void *LLVMCreatePassManager();
void LLVMAddScalarReplAggregatesPass(void *);
void LLVMAddFunctionInliningPass(void *);
void LLVMAddInstructionCombiningPass(void *);
unsigned LLVMRunPassManager(void *, void *);
}
#define RESOLVE(lib, f)                                                                                          \
    auto f = reinterpret_cast<decltype(&::f)>(dlsym(lib, #f));                                                   \
    if (!f)                                                                                                      \
    return refuse(#f " unavailable")

// The renderer's 16-bit input records describe shader values. Vertex buffer offsets, strides,
// and formats arrive later on MTLRenderPipelineDescriptor.vertexDescriptor.
// Compares them with the AIR's own air.vertex_input / air.fragment_input (user(slotN)) types: 0 when they agree or the
// description is empty, 1 when they differ (difference names each differing slot with both types; the caller builds from
// the AIR metadata, which carries the layout the function was generated for), -1 when either side cannot be read.
static int compareInputs(void *llvmHandle, void *module, const char *stage, NSData *description,
                         std::string &difference) {
    difference.clear();
    if (!description.length)
        return 0;
    auto LLVMGetNamedMetadataOperands =
        (decltype(&::LLVMGetNamedMetadataOperands))dlsym(llvmHandle, "LLVMGetNamedMetadataOperands");
    auto LLVMGetMDNodeNumOperands =
        (decltype(&::LLVMGetMDNodeNumOperands))dlsym(llvmHandle, "LLVMGetMDNodeNumOperands");
    auto LLVMGetMDNodeOperands = (decltype(&::LLVMGetMDNodeOperands))dlsym(llvmHandle, "LLVMGetMDNodeOperands");
    auto LLVMGetMDString = (decltype(&::LLVMGetMDString))dlsym(llvmHandle, "LLVMGetMDString");
    auto LLVMIsAMDString = (decltype(&::LLVMIsAMDString))dlsym(llvmHandle, "LLVMIsAMDString");
    auto LLVMIsAMDNode = (decltype(&::LLVMIsAMDNode))dlsym(llvmHandle, "LLVMIsAMDNode");
    auto LLVMIsAConstantInt = (decltype(&::LLVMIsAConstantInt))dlsym(llvmHandle, "LLVMIsAConstantInt");
    auto LLVMConstIntGetZExtValue =
        (decltype(&::LLVMConstIntGetZExtValue))dlsym(llvmHandle, "LLVMConstIntGetZExtValue");
    if (!LLVMGetNamedMetadataOperands || !LLVMGetMDNodeNumOperands || !LLVMGetMDNodeOperands ||
        !LLVMGetMDString || !LLVMIsAMDString || !LLVMIsAMDNode || !LLVMIsAConstantInt ||
        !LLVMConstIntGetZExtValue) {
        difference = "the LLVM metadata API is unavailable";
        return -1;
    }
    auto children = [&](void *node) {
        std::vector<void *> values;
        if (node && LLVMIsAMDNode(node)) {
            auto n = LLVMGetMDNodeNumOperands(node);
            if (n && n <= 65536) {
                values.resize(n);
                LLVMGetMDNodeOperands(node, values.data());
            }
        }
        return values;
    };
    auto text = [&](void *value) -> std::string {
        unsigned n = 0;
        const char *p = value && LLVMIsAMDString(value) ? LLVMGetMDString(value, &n) : nullptr;
        return p ? std::string(p, n) : std::string();
    };
    void *entry = nullptr;
    LLVMGetNamedMetadataOperands(module, stage, &entry);
    auto fields = children(entry);
    if (fields.size() < 3) {
        difference = std::string("the AIR ") + stage + " metadata has no input list";
        return -1;
    }
    std::string slotTypes[64];
    for (void *arg : children(fields[2])) {
        auto a = children(arg);
        if (a.size() < 2)
            continue;
        auto role = text(a[1]);
        if (role != "air.vertex_input" && role != "air.fragment_input")
            continue;
        unsigned long long slot = 64;
        std::string name;
        for (size_t i = 2; i < a.size(); ++i) {
            auto key = text(a[i]);
            if (key == "air.arg_type_name" && i + 1 < a.size())
                name = text(a[i + 1]);
            if (role == "air.vertex_input" && key == "air.location_index" && i + 1 < a.size() &&
                LLVMIsAConstantInt(a[i + 1]))
                slot = LLVMConstIntGetZExtValue(a[i + 1]);
            if (role == "air.fragment_input" && key.compare(0, 9, "user(slot") == 0) {
                unsigned n;
                int consumed = 0;
                if (sscanf(key.c_str(), "user(slot%u)%n", &n, &consumed) == 1 && consumed == (int)key.size())
                    slot = n;
            }
        }
        if (slot < 64)
            slotTypes[slot] = name;
    }
    uint16_t count;
    const uint8_t *data = (const uint8_t *)description.bytes;
    if (description.length < 2) {
        difference = "the input description holds " + std::to_string(description.length) +
                     " byte(s); its count alone needs 2";
        return -1;
    }
    memcpy(&count, data, 2);
    if (description.length != 2u + 2u * count) {
        difference = "the input description is " + std::to_string(description.length) + " bytes for a count of " +
                     std::to_string(count) + " (2 + 2 x count expected)";
        return -1;
    }
    struct Scalar {
        unsigned first;
        const char *name;
    };
    static const Scalar scalars[] = {
        {MTLDataTypeFloat, "float"}, {MTLDataTypeHalf, "half"},   {MTLDataTypeInt, "int"},
        {MTLDataTypeUInt, "uint"},   {MTLDataTypeShort, "short"}, {MTLDataTypeUShort, "ushort"},
        {MTLDataTypeChar, "char"},   {MTLDataTypeUChar, "uchar"}, {MTLDataTypeBool, "bool"}};
    unsigned differing = 0;
    for (unsigned i = 0; i < count; ++i) {
        uint16_t record;
        memcpy(&record, data + 2 + 2 * i, 2);
        if (record & 3)
            continue; // system semantics are carried by AIR builtin roles
        unsigned type = (record >> 2) & 63, slot = (record >> 8) & 63;
        std::string renderer = "type " + std::to_string(type);
        for (auto s : scalars)
            if (type >= s.first && type < s.first + 4) {
                renderer = s.name;
                if (type > s.first)
                    renderer += std::to_string(type - s.first + 1);
                break;
            }
        if (renderer == slotTypes[slot])
            continue;
        if (++differing <= 8) {
            if (differing > 1)
                difference += "; ";
            difference += "slot " + std::to_string(slot) + ": renderer " + renderer + ", AIR " +
                          (slotTypes[slot].empty() ? std::string("none") : slotTypes[slot]);
        }
    }
    if (differing > 8)
        difference += "; and " + std::to_string(differing - 8) + " more";
    return differing ? 1 : 0;
}

int convert() {
    NBGLRequest req{};
    if (!nbGLTransfer(0, &req, sizeof(req), false) || req.irSize < 8 || req.irSize > nbGLLimit ||
        req.inputsSize > 2 + 2 * UINT16_MAX || req.variantSize > nbGLLimit || req.stage < 1 || req.stage > 3)
        return refuse("bad request");
    std::vector<uint8_t> ir(req.irSize), variant(req.variantSize);
    if (!nbGLTransfer(0, ir.data(), ir.size(), false) || !nbGLTransfer(0, variant.data(), variant.size(), false))
        return refuse("short request");
    NSMutableData *inputs = [NSMutableData dataWithLength:req.inputsSize];
    if (!nbGLTransfer(0, inputs.mutableBytes, inputs.length, false))
        return refuse("short input description");
    uint32_t size;
    memcpy(&size, ir.data(), 4);
    if (size != ir.size() - 4)
        return refuse("GLVM length mismatch");

    void *l = dlopen(llvm, RTLD_NOW | RTLD_LOCAL), *v = dlopen(glvm, RTLD_NOW | RTLD_LOCAL),
         *g = dlopen(plugin, RTLD_NOW | RTLD_LOCAL);
    if (!l || !v || !g)
        return refuse("system GL compiler 32023 unavailable");
    RESOLVE(l, LLVMContextCreate);
    RESOLVE(l, LLVMGetNamedMetadataNumOperands);
    RESOLVE(l, LLVMGetNamedFunction);
    RESOLVE(l, LLVMSetValueName2);
    RESOLVE(l, LLVMWriteBitcodeToMemoryBuffer);
    RESOLVE(l, LLVMGetBufferSize);
    RESOLVE(l, LLVMGetBufferStart);
    RESOLVE(l, LLVMCreatePassManager);
    RESOLVE(l, LLVMAddScalarReplAggregatesPass);
    RESOLVE(l, LLVMAddFunctionInliningPass);
    RESOLVE(l, LLVMAddInstructionCombiningPass);
    RESOLVE(l, LLVMRunPassManager);
    RESOLVE(g, oglCodeGenServiceInitialize);
    RESOLVE(v, oglCodeGenServiceGenerateIR);
    RESOLVE(g, oglCodeGenServiceGenerateIRWithPluginDataAndPluginReturnData);
    oglCodeGenServiceInitialize();
    void *ctx = LLVMContextCreate(), *info = nullptr, *module = nullptr;
    size_t infoSize = 0;
    if (variant.empty()) {
        module = oglCodeGenServiceGenerateIR(ctx, ir.data() + 4, size);
        if (!module)
            return refuse("GLVM base did not produce AIR");
        void *entry = LLVMGetNamedFunction(module, "#main");
        if (entry) {
            if (LLVMGetNamedFunction(module, "__main"))
                return refuse("ambiguous base entry");
            LLVMSetValueName2(entry, "__main", 6);
        }
    } else {
        module = oglCodeGenServiceGenerateIRWithPluginDataAndPluginReturnData(
            ctx, ir.data() + 4, size, variant.data(), variant.size(), &info, &infoSize);
    }
    const char *stage[] = {"", "air.vertex", "air.fragment", "air.kernel"};
    if (!module || !LLVMGetNamedFunction(module, "__main") ||
        LLVMGetNamedMetadataNumOperands(module, stage[req.stage]) != 1)
        return refuse("missing entry or stage mismatch");
    if (variant.empty()) {
        // A differing description is not a failed build: the AIR metadata carries the layout the GLVM compiler generated
        // the function for, so it is built from that (as every variant is) and the difference is named once for the log.
        std::string difference;
        int match = compareInputs(l, module, stage[req.stage], inputs, difference);
        if (match < 0)
            return refuse(difference.c_str());
        if (match > 0)
            fprintf(stderr, "NAM GL compiler: input description differs from the AIR %s inputs (%s); building from the "
                            "AIR metadata\n",
                    stage[req.stage], difference.c_str());
    }
    // Prefer the renderer's function body over matching its spelling to an AIR intrinsic.
    // Link-once definitions let LLVM import just the dependency closure, including internal tables.
    RESOLVE(l, LLVMGetFirstFunction);
    RESOLVE(l, LLVMGetNextFunction);
    RESOLVE(l, LLVMIsDeclaration);
    RESOLVE(l, LLVMGetFirstUse);
    RESOLVE(l, LLVMGetValueName2);
    void *builtins = nullptr;
    bool needBodies = false;
    for (void *f = LLVMGetFirstFunction(module); f; f = LLVMGetNextFunction(f)) {
        if (!LLVMIsDeclaration(f) || !LLVMGetFirstUse(f))
            continue;
        size_t n = 0;
        const char *name = LLVMGetValueName2(f, &n);
        if (n < 8 || memcmp(name, "gld_air.", 8))
            continue;
        if (!builtins) {
            RESOLVE(l, LLVMCreateMemoryBufferWithMemoryRangeCopy);
            RESOLVE(l, LLVMParseBitcodeInContext2);
            NSData *bc =
                [NSData dataWithContentsOfFile:@"/System/Library/Extensions/AppleMetalOpenGLRenderer.bundle/"
                                               @"Contents/Resources/GLDBuiltins.bc"];
            if (!bc || bc.length > nbGLLimit)
                return refuse("GLDBuiltins unavailable");
            void *b = LLVMCreateMemoryBufferWithMemoryRangeCopy(static_cast<const char *>(bc.bytes), bc.length,
                                                                "GLDBuiltins");
            if (LLVMParseBitcodeInContext2(ctx, b, &builtins) || !builtins)
                return refuse("invalid system GLDBuiltins");
        }
        std::string symbol(name, n);
        void *body = LLVMGetNamedFunction(builtins, symbol.c_str());
        if (body && !LLVMIsDeclaration(body)) {
            needBodies = true;
            break;
        }
    }
    if (needBodies) {
        RESOLVE(l, LLVMSetLinkage);
        RESOLVE(l, LLVMGetLinkage);
        RESOLVE(l, LLVMLinkModules2);
        RESOLVE(l, LLVMGetFirstNamedMetadata);
        auto erase = (void (*)(void *))dlsym(l, "_ZN4llvm11NamedMDNode15eraseFromParentEv");
        if (!erase)
            return refuse("cannot isolate GLDBuiltins module metadata");
        while (void *md = LLVMGetFirstNamedMetadata(builtins))
            erase(md);
        for (void *f = LLVMGetFirstFunction(builtins); f; f = LLVMGetNextFunction(f)) {
            if (!LLVMIsDeclaration(f) && LLVMGetLinkage(f) == 0)
                LLVMSetLinkage(f, 3); // LLVMLinkOnceODRLinkage
        }
        if (LLVMLinkModules2(module, builtins))
            return refuse("GLDBuiltins link failed");
    }
    // GLVM emits the pre-SSA shader. Promote local aggregates and inline the plugin wrapper's call.
    void *pm = LLVMCreatePassManager();
    LLVMAddScalarReplAggregatesPass(pm);
    LLVMAddFunctionInliningPass(pm);
    LLVMAddInstructionCombiningPass(pm);
    RESOLVE(l, LLVMAddGlobalDCEPass);
    LLVMAddGlobalDCEPass(pm);
    LLVMRunPassManager(pm, module);
    void *buffer = LLVMWriteBitcodeToMemoryBuffer(module);
    size_t length = buffer ? LLVMGetBufferSize(buffer) : 0;
    if (!length || length > nbGLLimit || infoSize > nbGLLimit || (infoSize && !info))
        return refuse("compiler output size");
    NBGLReply reply = {static_cast<uint32_t>(length), static_cast<uint32_t>(infoSize)};
    return !(nbGLTransfer(1, &reply, sizeof(reply), true) &&
             nbGLTransfer(1, const_cast<char *>(LLVMGetBufferStart(buffer)), length, true) &&
             nbGLTransfer(1, info, infoSize, true));
}
} // namespace
int main() {
    rlimit noCore = {0, 0};
    setrlimit(RLIMIT_CORE, &noCore);
    alarm(20);
    @autoreleasepool {
        return convert();
    }
}
