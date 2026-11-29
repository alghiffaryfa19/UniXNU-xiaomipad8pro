/* SPDX-License-Identifier: MIT */
/* The real BoAlloc and BoFree paths over test_poolbypass's software SMMU/CP fixture. */
#define main poolBypassFixtureMain
#include "test_poolbypass.cpp"
#undef main
#include "A830GpuTier.h"
#include "NativeAdrenoKopt.h"
#include <array>
#include <memory>
#include <thread>

using namespace a830tier;
static constexpr uint64_t MiB=1ull<<20;
using Runs=std::array<Run,3>;
static constexpr Runs smallRuns={{{kRegionLo,kSlab},{kRegionLo+3*kSlab,kSlab},{kRegionLo+5*kSlab,kSlab}}};
static constexpr Runs fullRuns={{{kRegionLo,758*MiB},{0x8b0000000ull,84*MiB},{0x8b5800000ull,28*MiB}}};
static std::vector<a830tier::Span> zeroed;

static NativeAdrenoMemory *allocate(Path &path,uint64_t bytes,uint32_t flags,uint64_t &handle)
{
    const NativeAdrenoAbiBoAlloc request{bytes,12,flags};
    NativeAdrenoAbiBoAllocReply reply{};
    CHECK(path.client.dispatch(NativeAdrenoMethodBoAlloc,&request,sizeof(request),&reply,sizeof(reply),&ringclock)==
          kIOReturnSuccess && reply.handle);
    handle=reply.handle;
    auto *memory=path.client.memoryOf(handle);
    CHECK(memory && memory->bytes()==bytes);
    return memory;
}

static void freeBo(Path &path,uint64_t handle)
{
    const auto *memory=path.client.memoryOf(handle);
    CHECK(memory);
    const bool lockMemory=memory->sharedBacking() || memory->imported() || memory->scanout();
    const int before=memoryTaken;
    const NativeAdrenoAbiBoFree request{handle};
    CHECK(path.client.freeBo(&request)==kIOReturnSuccess);
    CHECK(!memoryDepth && memoryTaken==before+int(lockMemory));
    CHECK(!path.client.memoryOf(handle));
}

static void configure(unsigned mode,unsigned passMask=5,const Runs &runs=smallRuns,bool wc=true,bool coherent=false,
                      unsigned bits=36)
{
    uint8_t property[pianoxram::kMaxRuns * pianoxram::kRecordBytes]={};
    for (size_t i=0;i<runs.size();++i) {
        uint8_t *record=property+i*pianoxram::kRecordBytes;
        for (unsigned b=0;b<8;++b) {
            record[b]=uint8_t(runs[i].base>>(8*b));
            record[8+b]=uint8_t(runs[i].size>>(8*b));
        }
        record[16]=pianoxram::Region1;
        record[20]=pianoxram::UseGpu;
    }
    CHECK(NativeAdrenoMemory::configureTier(mode,property,sizeof property,0x8c0004000ull,0x33fe00000ull)==
          (mode?Parse::ok:Parse::absent));
    struct Probe {unsigned mask,calls;bool inactive;};
    Probe probe{passMask,0,!mode};
    NativeAdrenoMemory::qualifyTier(bits,wc,coherent,[](uint64_t,unsigned run,void *ctx) {
        auto &state=*static_cast<Probe *>(ctx);
        CHECK(!state.inactive && !NativeAdrenoMemory::tierEligible(kSlab));
        ++state.calls;
        return (state.mask&(1u<<run))!=0;
    },&probe,nullptr);
    CHECK(probe.calls==(mode && wc && !coherent && bits==36?6u:0u));
}

static void checkCapability(Path &path,bool available)
{
    NativeAdrenoAbiParams params{};
    CHECK(path.client.query(&params)==kIOReturnSuccess);
    CHECK(params.flags==(available?NativeAdrenoParamsHostImport|NativeAdrenoParamsGpuPrivate:NativeAdrenoParamsHostImport));
}

static void checkCpuMapDenied(Path &path,uint64_t handle)
{
    auto *memory=path.client.memoryOf(handle);
    CHECK(memory && memory->tier() && !memory->mapping() && !memory->retainVmCpuDescriptor());
    const uint32_t token=path.client.tokenOf(handle);
    const NativeAdrenoAbiBoCpuMap request{handle};
    NativeAdrenoAbiBoCpuMapReply view{token,0,kSlab};
    CHECK(path.client.dispatch(NativeAdrenoMethodBoCpuMap,&request,sizeof(request),&view,sizeof(view),&ringclock)==
          kIOReturnUnsupported);
    CHECK(view.token==token && view.bytes==kSlab); // dispatch publishes a reply only on success
    CHECK(!path.client.mappingLeases(token) && !path.client.memoryForToken(token));
}

static void testImports(Path &path)
{
    void *task=reinterpret_cast<void *>(2);
    const NativeAdrenoAbiBoImport request{0x10000000,2*kPage};
    const auto before=NativeAdrenoMemory::tierStats();
    CHECK(before.requests[NativeAdrenoTierHostImport]==0 && before.requests[NativeAdrenoTierScanoutImport]==0);
    const auto liveImports=fixture.imports_live;
    NativeAdrenoAbiBoAllocReply imported{};
    CHECK(path.client.importBo(&request,task,&imported)==kIOReturnSuccess);
    auto *memory=path.client.memoryOf(imported.handle);
    CHECK(memory && memory->imported() && !memory->tier());
    freeBo(path,imported.handle);

    IOMemoryDescriptor *scanout=IOMemoryDescriptor::withAddressRange(0x20000000,request.bytes,kIOMemoryMapperNone,task);
    CHECK(scanout);
    const NativeAdrenoScanoutMapping mapping{task,request.address,request.bytes,scanout};
    path.client.setScanout(&mapping);
    CHECK(path.client.importBo(&request,task,&imported)==kIOReturnSuccess);
    memory=path.client.memoryOf(imported.handle);
    CHECK(memory && memory->scanout() && !memory->tier() && memory->spans()[0].physical==scanout->physical_base);
    freeBo(path,imported.handle);
    const size_t metadata=fixture.metadata.size();
    const auto liveBOs=path.client.liveObjects();

    // The first page is outside the tier and the second aliases a qualified slab.
    scanout->physical_base=kRegionLo-2*kPage;
    CHECK(path.client.importBo(&request,task,&imported)==kIOReturnUnsupported && !imported.handle);
    path.client.setScanout(nullptr);
    scanout->release();
    const auto nextPhysical=fixture.next_physical;
    const auto completed=fixture.completed;
    fixture.next_physical=kRegionLo-2*kPage;
    CHECK(path.client.importBo(&request,task,&imported)==kIOReturnUnsupported && !imported.handle);
    fixture.next_physical=nextPhysical;
    CHECK(fixture.completed==completed+1 && fixture.imports_live==liveImports && fixture.metadata.size()==metadata);
    CHECK(path.client.liveObjects()==liveBOs);
    const auto after=NativeAdrenoMemory::tierStats();
    CHECK(after.requests[NativeAdrenoTierHostImport]==2 && after.requests[NativeAdrenoTierScanoutImport]==2);
    CHECK(after.requests[NativeAdrenoTierImportDenied]==2 && after.allocations==before.allocations &&
          after.refusals==before.refusals && after.used_bytes==before.used_bytes && after.free_bytes==before.free_bytes);
}

static void testFullTier(Path &path,size_t poolFree)
{
    configure(1,7,fullRuns);
    checkCapability(path,true);
    constexpr uint64_t capacity=870*MiB;
    constexpr uint64_t sizes[]={128*MiB,128*MiB,128*MiB,128*MiB,128*MiB,128*MiB,102*MiB};
    uint64_t handles[std::size(sizes)]{};
    const auto liveDescriptors=fixture.live.size();
    const auto metadata=fixture.metadata.size();
    zeroed.clear();
    uint64_t remaining=capacity;
    unsigned run=0;
    uint64_t runOffset=0;
    std::vector<Span> expectedZeroes;
    for (size_t i=0;i<std::size(sizes);++i) {
        auto *memory=allocate(path,sizes[i],NativeAdrenoBoAllocGpuPrivate,handles[i]);
        CHECK(memory->tier() && !memory->pooled() && !memory->unmapped());
        uint64_t offset=0;
        for (size_t span=0;span<memory->spanCount();++span) {
            CHECK(run<fullRuns.size() && offset<sizes[i]);
            const auto &piece=memory->spans()[span];
            const auto bytes=std::min(sizes[i]-offset,fullRuns[run].size-runOffset);
            CHECK(piece.offset==offset && piece.physical==fullRuns[run].base+runOffset && piece.bytes==bytes);
            expectedZeroes.push_back({piece.physical,piece.bytes});
            offset+=bytes;
            runOffset+=bytes;
            if(runOffset==fullRuns[run].size) {++run;runOffset=0;}
        }
        CHECK(offset==sizes[i]);
        remaining-=sizes[i];
        const auto stats=NativeAdrenoMemory::tierStats();
        CHECK(stats.free_bytes==remaining && stats.used_bytes==capacity-remaining && stats.refusals==0);
    }
    CHECK(!remaining && run==fullRuns.size() && fixture.live.size()==liveDescriptors);
    CHECK(path.client.liveObjects()==std::size(sizes));

    // Leave the ordinary BO pool enabled. An exhausted tier request should use pageable XNU backing.
    CHECK(!NativeAdrenoPoolBypassed());
    NativeAdrenoMemory::setUnmappedUser(false);
    const auto pagedAllocs=w(&native_adreno_p0b_alloc[NativeAdrenoPathUser][0]);
    for (uint64_t refusal=1;refusal<=3;++refusal) {
        uint64_t handle=0;
        auto *fallback=allocate(path,kSlab,NativeAdrenoBoAllocGpuPrivate,handle);
        CHECK(fallback->unmapped() && !fallback->tier() && !fallback->pooled() && fallback->spanCount()==kSlab/kPage);
        auto *descriptor=fallback->retainVmCpuDescriptor();
        CHECK(descriptor && descriptor->vm_object && descriptor->bytes==kSlab);
        const auto *contents=static_cast<const uint8_t *>(descriptor->raw);
        CHECK(std::all_of(contents,contents+kSlab,[](uint8_t byte) {return byte==0;}));
        descriptor->release();
        const auto stats=NativeAdrenoMemory::tierStats();
        CHECK(stats.free_bytes==0 && stats.used_bytes==capacity && stats.allocations==std::size(sizes));
        CHECK(stats.refusals==refusal && stats.requests[NativeAdrenoTierPrivate]==std::size(sizes)+refusal);
        CHECK(stats.requests[NativeAdrenoTierHostImport]==0 && stats.requests[NativeAdrenoTierScanoutImport]==0);
        CHECK(w(&native_adreno_p0b_alloc[NativeAdrenoPathUser][0])==pagedAllocs+refusal);
        freeBo(path,handle);
        CHECK(fixture.live.size()==liveDescriptors && NativeAdrenoMemory::poolFreeBytes()==poolFree);
    }
    NativeAdrenoMemory::setUnmappedUser(true);
    CHECK(zeroed.size()==expectedZeroes.size());
    size_t piece=0;
    for (uint64_t handle:handles) {
        const auto *memory=path.client.memoryOf(handle);
        CHECK(memory && memory->tier());
        for (size_t span=0;span<memory->spanCount();++span,++piece) {
            CHECK(piece<expectedZeroes.size());
            CHECK(zeroed[piece].pa==expectedZeroes[piece].pa && zeroed[piece].bytes==expectedZeroes[piece].bytes);
            CHECK(memory->spans()[span].physical==expectedZeroes[piece].pa &&
                  memory->spans()[span].bytes==expectedZeroes[piece].bytes);
        }
    }
    CHECK(piece==expectedZeroes.size());

    // Free the allocation crossing the first boundary while its neighbors are live, then reuse its exact spans.
    constexpr size_t crossing=5;
    freeBo(path,handles[crossing]);
    CHECK(NativeAdrenoMemory::tierStats().free_bytes==sizes[crossing]);
    auto *reused=allocate(path,sizes[crossing],NativeAdrenoBoAllocGpuPrivate,handles[crossing]);
    CHECK(reused->tier() && reused->spanCount()==2 && reused->spans()[0].physical==expectedZeroes[crossing].pa);
    CHECK(reused->spans()[1].physical==fullRuns[1].base && NativeAdrenoMemory::tierStats().free_bytes==0);
    for (uint64_t handle:handles) freeBo(path,handle);
    CHECK(NativeAdrenoMemory::tierStats().free_bytes==capacity && !NativeAdrenoMemory::tierStats().used_bytes);
    CHECK(fixture.live.size()==liveDescriptors && fixture.metadata.size()==metadata && !path.client.liveObjects());
}

static void testModeOneWorkload(Path &path,size_t poolFree)
{
    configure(1,7,fullRuns);
    checkCapability(path,true);
    constexpr uint64_t capacity=870*MiB;
    constexpr uint64_t usedMiB[]={0,2,6,14,30,62,126};
    uint64_t handles[std::size(usedMiB)-1]{};
    const auto liveDescriptors=fixture.live.size();
    const auto metadata=fixture.metadata.size();
    auto stats=NativeAdrenoMemory::tierStats();
    CHECK(stats.mode==1 && std::strcmp(stats.state,"ready")==0 && stats.pass_mask==7);
    CHECK(stats.free_bytes==capacity && !stats.used_bytes && !stats.allocations && !stats.refusals);
    for (auto count:stats.requests) CHECK(count==0);

    for (size_t i=0;i<std::size(handles);++i) {
        const uint64_t previous=usedMiB[i]*MiB;
        const uint64_t used=usedMiB[i+1]*MiB;
        auto *memory=allocate(path,used-previous,NativeAdrenoBoAllocGpuPrivate,handles[i]);
        CHECK(memory->tier() && memory->spanCount()==1);
        CHECK(memory->spans()[0].physical==kRegionLo+previous && memory->spans()[0].bytes==used-previous);
        stats=NativeAdrenoMemory::tierStats();
        CHECK(stats.used_bytes==used && stats.free_bytes==capacity-used && stats.allocations==i+1);
        CHECK(stats.requests[NativeAdrenoTierPrivate]==i+1 && !stats.refusals);
        CHECK(!stats.requests[NativeAdrenoTierImportDenied] && !stats.requests[NativeAdrenoTierCpuMapDenied]);
    }
    CHECK(path.client.liveObjects()==std::size(handles));
    CHECK(path.client.releaseAll(&ringclock,1000)==kIOReturnSuccess);
    stats=NativeAdrenoMemory::tierStats();
    CHECK(stats.free_bytes==capacity && !stats.used_bytes && stats.allocations==std::size(handles));
    CHECK(!path.client.liveObjects() && NativeAdrenoMemory::poolFreeBytes()==poolFree);
    CHECK(fixture.live.size()==liveDescriptors && fixture.metadata.size()<metadata && !memoryDepth);
}

// A cached descriptor, a pending lookup and each installed mapping can all
// independently hold the same descriptor. Only its destructor drops the pin.
struct CpuDescriptor {
    NativeAdrenoTierBacking *backing;
    explicit CpuDescriptor(const NativeAdrenoMemory &memory):backing(memory.retainTierBacking()) {CHECK(backing);}
    ~CpuDescriptor() {CHECK(NativeAdrenoMemory::releaseTierBacking(backing));}
};

static NativeAdrenoAbiBoCpuUnmap lease(Path &path,uint64_t handle)
{
    const NativeAdrenoAbiBoCpuMap request{handle};
    NativeAdrenoAbiBoCpuMapReply view{};
    CHECK(path.client.cpuMap(&request,&view)==kIOReturnSuccess);
    CHECK(path.client.memoryForToken(view.token)==path.client.memoryOf(handle));
    return {handle,view.token,0};
}

static void testCpuViewLifetime(Path &path)
{
    using namespace a830tier;
    configure(2);
    CHECK(path.client.open(NativeAdrenoAbiVersion,&path.vm,&path.execbuf,&path.ring,32,36,
        NativeAdrenoClientMinObjects)==kIOReturnSuccess);
    uint64_t handle=0,replacement=0;
    auto *memory=allocate(path,kPage,NativeAdrenoBoAllocGpuPrivate,handle);
    CHECK(memory->tier());
    const auto oldPa=memory->spans()[0].physical;
    const NativeAdrenoAbiBoCpuMap deniedMap{handle};
    NativeAdrenoAbiBoCpuMapReply deniedView{};
    CHECK(path.client.cpuMap(&deniedMap,&deniedView)==kIOReturnUnsupported);
    auto cached=std::make_shared<CpuDescriptor>(*memory);
    auto pendingLookup=cached;
    auto unregisteredMap=cached;  // Reference survives BO free until teardown finishes.
    CHECK(NativeAdrenoMemory::tierStats().free_bytes==kSlab);
    const uint32_t oldToken=path.client.tokenOf(handle);
    cached.reset();
    freeBo(path,handle);
    CHECK(!path.client.memoryForToken(oldToken));
    CHECK(NativeAdrenoMemory::tierStats().free_bytes==kSlab);

    // Exhaust the fresh token slots, then allocate a new private BO with the old token
    // while the first BO's slab is still awaiting the delayed descriptor release.
    for(size_t n=0;n<path.client.capacity();++n) {
        CHECK(allocate(path,kPage,NativeAdrenoBoAllocGpuPrivate,replacement)->spans()[0].physical!=oldPa);
        if(path.client.tokenOf(replacement)==oldToken)break;
        freeBo(path,replacement);
    }
    CHECK(path.client.tokenOf(replacement)==oldToken && replacement!=handle);

    pendingLookup.reset();        // An old descriptor lookup aborts before mapping.
    CHECK(NativeAdrenoMemory::tierStats().free_bytes==0);
    unregisteredMap.reset();      // Teardown drops the last reference; slab returns to tier.
    CHECK(NativeAdrenoMemory::tierStats().free_bytes==kSlab);
    uint64_t reused=0;
    CHECK(allocate(path,kPage,NativeAdrenoBoAllocGpuPrivate,reused)->spans()[0].physical==oldPa);
    freeBo(path,reused);

    // Client exit clears all core BOs; an outstanding tier descriptor keeps its slab pinned until dropped.
    memory=path.client.memoryOf(replacement);
    CHECK(memory && memory->tier());
    const auto replacementPa=memory->spans()[0].physical;
    cached=std::make_shared<CpuDescriptor>(*memory);
    auto registeredMap=cached;
    pendingLookup=cached;
    cached.reset();
    registeredMap.reset();
    CHECK(path.client.releaseAll(&ringclock,1000)==kIOReturnSuccess);
    CHECK(NativeAdrenoMemory::tierStats().free_bytes==kSlab);
    pendingLookup.reset();
    CHECK(NativeAdrenoMemory::tierStats().free_bytes==2*kSlab);
    NativeAdrenoMemory next;
    CHECK(next.allocateTier(2*kSlab,36)==kIOReturnSuccess);
    CHECK(next.spans()[0].physical==oldPa && next.spans()[1].physical==replacementPa);
    CHECK(next.release()==kIOReturnSuccess);

    // Regular non-tier CPU views still prevent freeBo while leased and reject stale unmaps after token reuse.
    CHECK(path.client.open(NativeAdrenoAbiVersion,&path.vm,&path.execbuf,&path.ring,32,36,
        NativeAdrenoClientMinObjects)==kIOReturnSuccess);
    uint64_t regHandle=0,regRepl=0;
    CHECK(!allocate(path,kPage,0,regHandle)->tier());
    const auto unmap=lease(path,regHandle);
    const NativeAdrenoAbiBoFree liveView{regHandle};
    CHECK(path.client.freeBo(&liveView)==kIOReturnBusy);
    CHECK(path.client.cpuUnmap(&unmap)==kIOReturnSuccess);
    freeBo(path,regHandle);
    for(size_t n=0;n<path.client.capacity();++n) {
        CHECK(!allocate(path,kPage,0,regRepl)->tier());
        if(path.client.tokenOf(regRepl)==unmap.token)break;
        freeBo(path,regRepl);
    }
    CHECK(path.client.tokenOf(regRepl)==unmap.token && regRepl!=regHandle);
    const auto replUnmap=lease(path,regRepl);
    CHECK(path.client.cpuUnmap(&unmap)==kIOReturnBadArgument);
    CHECK(path.client.mappingLeases(replUnmap.token)==1);
    CHECK(path.client.cpuUnmap(&replUnmap)==kIOReturnSuccess);
    freeBo(path,regRepl);
    CHECK(path.client.releaseAll(&ringclock,1000)==kIOReturnSuccess);

    // The BO and the last descriptor may drop their references on different threads.
    for(unsigned n=0;n<64;++n) {
        NativeAdrenoMemory bo;
        CHECK(bo.allocateTier(kPage,36)==kIOReturnSuccess);
        std::thread vm([view=std::make_shared<CpuDescriptor>(bo)]() mutable {view.reset();});
        CHECK(bo.release()==kIOReturnSuccess);
        vm.join();
        CHECK(NativeAdrenoMemory::tierStats().free_bytes==2*kSlab);
    }
}

/* Pool 2 (region0, stage 3) through the real BoAlloc/BoMap/BoFree paths: region1 first, then region0 across segments; the
 * stage gate; slab zeroing of region0 spans; GPU map with tier (non-cacheable) leaves; the import alias denial for a region0
 * slab; the pool switch with its pageable fallback; the pool-2-first order (=3, region1 fallback, =1 back) and every slab
 * back at the end. */
struct Pool2Slabs {
    std::vector<uint64_t> tested,armed,checked;
    static bool test(uint64_t pa,void *c) {static_cast<Pool2Slabs *>(c)->tested.push_back(pa);return true;}
    static void arm(uint64_t pa,void *c) {static_cast<Pool2Slabs *>(c)->armed.push_back(pa);}
    static bool check(uint64_t pa,void *c) {
        auto &s=*static_cast<Pool2Slabs *>(c);
        s.checked.push_back(pa);
        return std::find(s.armed.begin(),s.armed.end(),pa)!=s.armed.end();
    }
};
static constexpr uint64_t kFd=0xa7000000ull,kDxe=0xc7400000ull;
static void configurePool2(unsigned stage,Pool2Slabs &slabs)
{
    struct Record {uint64_t base,size;uint32_t bank,use;};
    const Record records[]={{kRegionLo,2*kSlab,pianoxram::Region1,pianoxram::UseGpu},
                            {kFd,kSlab,pianoxram::Region0,pianoxram::UseGpu},{kDxe,2*kSlab,pianoxram::Region0,pianoxram::UseGpu}};
    uint8_t property[pianoxram::kMaxRuns*pianoxram::kRecordBytes]={};
    for(size_t i=0;i<std::size(records);++i) {
        uint8_t *record=property+i*pianoxram::kRecordBytes;
        for(unsigned b=0;b<8;++b) {record[b]=uint8_t(records[i].base>>(8*b));record[8+b]=uint8_t(records[i].size>>(8*b));}
        record[16]=uint8_t(records[i].bank);record[20]=uint8_t(records[i].use);
    }
    CHECK(NativeAdrenoMemory::configureTier(2,property,sizeof property,0x8c0004000ull,0x33fe00000ull,stage)==Parse::ok);
    SlabHooks hooks;
    hooks.test=Pool2Slabs::test;hooks.arm=Pool2Slabs::arm;hooks.check=Pool2Slabs::check;hooks.ctx=&slabs;
    NativeAdrenoMemory::qualifyTier(36,true,false,[](uint64_t,unsigned,void *) {return true;},nullptr,nullptr,&hooks);
}

static void testPool2Bo(Path &path)
{
    CHECK(path.client.open(NativeAdrenoAbiVersion,&path.vm,&path.execbuf,&path.ring,32,36,
        NativeAdrenoClientMinObjects)==kIOReturnSuccess);
    Pool2Slabs early;
    configurePool2(1,early);
    auto stats=NativeAdrenoMemory::tierStats();
    CHECK(stats.runs==1 && stats.pass_mask==1 && stats.free_bytes==2*kSlab && !stats.pool2_runs && !stats.pool2_open);
    CHECK(stats.stage==1 && stats.pool2_records==2 && stats.pool2_stage_skipped==2 && early.tested.empty());
    CHECK(NativeAdrenoMemory::tierPool2(2)==-1 && NativeAdrenoMemory::tierPool2(3)==-1);   /* no pool 2: no switch, no order */

    Pool2Slabs slabs;
    configurePool2(3,slabs);
    checkCapability(path,true);
    stats=NativeAdrenoMemory::tierStats();
    CHECK(stats.runs==3 && stats.pass_mask==7 && stats.free_bytes==5*kSlab && stats.pool2_runs==2 && stats.pool2_open);
    CHECK(stats.pool2_total_bytes==3*kSlab && stats.virgin_slabs==3 && slabs.tested.size()==3 && slabs.armed.size()==3);
    zeroed.clear();
    /* Region1 first, then one BO across two region0 segments (the FD run and the DXE run). */
    uint64_t first=0,handle=0;
    auto *region1=allocate(path,2*kSlab,NativeAdrenoBoAllocGpuPrivate,first);
    CHECK(region1->tier() && region1->spanCount()==1 && region1->spans()[0].physical==kRegionLo && slabs.checked.empty());
    CHECK(zeroed.size()==1 && zeroed[0].pa==kRegionLo && zeroed[0].bytes==2*kSlab);
    zeroed.clear();
    auto *memory=allocate(path,kSlab+kPage,NativeAdrenoBoAllocGpuPrivate,handle);
    CHECK(memory->tier() && memory->writeCombined() && !memory->mapping() && memory->spanCount()==2);
    CHECK(memory->spans()[0].physical==kFd && memory->spans()[0].bytes==kSlab);
    CHECK(memory->spans()[1].physical==kDxe && memory->spans()[1].offset==kSlab && memory->spans()[1].bytes==kPage);
    CHECK(zeroed.size()==2 && zeroed[0].pa==kFd && zeroed[1].pa==kDxe && zeroed[1].bytes==kSlab);
    CHECK(slabs.checked.size()==2);   /* the canary of each region0 slab at its first allocation */
    stats=NativeAdrenoMemory::tierStats();
    CHECK(stats.free_bytes==kSlab && stats.virgin_slabs==1 && stats.pool2_free_bytes==kSlab && !stats.canary_hits);
    checkCpuMapDenied(path,handle);
    /* A one-page region0 BO in the GPU VM (the test aperture is 64 KiB): tier leaves, as region1's. */
    uint64_t small=0;
    auto *page=allocate(path,kPage,NativeAdrenoBoAllocGpuPrivate,small);
    CHECK(page->tier() && page->spans()[0].physical==kDxe+kSlab && NativeAdrenoMemory::tierStats().virgin_slabs==0);
    const NativeAdrenoAbiBoMap map{small,Base,3,1,3,0};
    NativeAdrenoAbiBoMapReply mapped{};
    CHECK(path.client.mapBo(&map,&mapped)==kIOReturnSuccess);
    checkCpuMapDenied(path,small);
    freeBo(path,small);

    /* A host import whose second page is a region0 tier slab is refused like a region1 alias. */
    void *task=reinterpret_cast<void *>(2);
    const NativeAdrenoAbiBoImport request{0x10000000,2*kPage};
    IOMemoryDescriptor *scanout=IOMemoryDescriptor::withAddressRange(0x20000000,request.bytes,kIOMemoryMapperNone,task);
    CHECK(scanout);
    scanout->physical_base=kFd-2*kPage;   /* as testImports: the second page is the slab */
    const NativeAdrenoScanoutMapping mapping{task,request.address,request.bytes,scanout};
    path.client.setScanout(&mapping);
    NativeAdrenoAbiBoAllocReply imported{};
    const auto denied=NativeAdrenoMemory::tierStats().requests[NativeAdrenoTierImportDenied];
    CHECK(path.client.importBo(&request,task,&imported)==kIOReturnUnsupported && !imported.handle);
    CHECK(NativeAdrenoMemory::tierStats().requests[NativeAdrenoTierImportDenied]==denied+1);
    path.client.setScanout(nullptr);
    scanout->release();

    /* Closed: a request that only region0 could hold falls back to pageable XNU memory; =3 reopens it; open again: it gets the slab. */
    CHECK(NativeAdrenoMemory::tierPool2(0)==0 && !NativeAdrenoMemory::tierStats().pool2_open);
    uint64_t fallback=0;
    CHECK(allocate(path,kSlab,NativeAdrenoBoAllocGpuPrivate,fallback)->unmapped());
    freeBo(path,fallback);
    CHECK(NativeAdrenoMemory::tierPool2(3)==0 && NativeAdrenoMemory::tierStats().pool2_open);
    CHECK(NativeAdrenoMemory::tierPool2(1)==0);
    uint64_t last=0;
    auto *tail=allocate(path,kSlab,NativeAdrenoBoAllocGpuPrivate,last);
    CHECK(tail->tier() && tail->spans()[0].physical==kDxe+kSlab);
    CHECK(NativeAdrenoMemory::tierPool2(2)==0 && NativeAdrenoMemory::tierStats().scans==1);
    freeBo(path,last);
    freeBo(path,handle);
    freeBo(path,first);
    stats=NativeAdrenoMemory::tierStats();
    CHECK(stats.free_bytes==5*kSlab && !stats.used_bytes && stats.pool2_free_bytes==3*kSlab && !stats.canary_hits);
    CHECK(!path.client.liveObjects());

    /* machdep.piano_gpu_tier_pool2=3 (pool 2 first): the first allocation takes a region0 run while region1 is empty, a full
     * pool 2 falls back to region1, =1 restores region1-first and the canary scan (=2) leaves the order alone. */
    CHECK(NativeAdrenoMemory::tierPool2(3)==0 && NativeAdrenoMemory::tierStats().pool2_first==1);
    uint64_t p2a=0,p2b=0,p2c=0;
    auto *pool2A=allocate(path,kSlab,NativeAdrenoBoAllocGpuPrivate,p2a);
    CHECK(pool2A->tier() && pool2A->spans()[0].physical==kFd);   /* a region0 run, not region1's lowest slab */
    auto *pool2B=allocate(path,2*kSlab,NativeAdrenoBoAllocGpuPrivate,p2b);
    CHECK(pool2B->tier() && pool2B->spanCount()==1 && pool2B->spans()[0].physical==kDxe && pool2B->spans()[0].bytes==2*kSlab);
    CHECK(NativeAdrenoMemory::tierStats().pool2_free_bytes==0);   /* pool 2 full */
    auto *region1A=allocate(path,kSlab,NativeAdrenoBoAllocGpuPrivate,p2c);
    CHECK(region1A->tier() && region1A->spans()[0].physical==kRegionLo);   /* full pool 2: region1 */
    CHECK(NativeAdrenoMemory::tierPool2(1)==0 && NativeAdrenoMemory::tierStats().pool2_first==0);
    freeBo(path,p2b);
    uint64_t p2d=0;
    auto *region1B=allocate(path,kSlab,NativeAdrenoBoAllocGpuPrivate,p2d);
    CHECK(region1B->tier() && region1B->spans()[0].physical==kRegionLo+kSlab);   /* region1 first although pool 2 has room */
    CHECK(NativeAdrenoMemory::tierPool2(2)==0 && NativeAdrenoMemory::tierStats().scans==2);
    freeBo(path,p2c);
    uint64_t p2e=0;
    auto *region1C=allocate(path,kSlab,NativeAdrenoBoAllocGpuPrivate,p2e);
    CHECK(region1C->tier() && region1C->spans()[0].physical==kRegionLo);   /* the scan changed no order */
    freeBo(path,p2a);freeBo(path,p2d);freeBo(path,p2e);
    stats=NativeAdrenoMemory::tierStats();
    CHECK(stats.free_bytes==5*kSlab && !stats.used_bytes && stats.pool2_free_bytes==3*kSlab && !stats.canary_hits &&
          !stats.pool2_first);
    CHECK(!path.client.liveObjects());
}

int main()
{
    NativeAdrenoMemory::setUnmappedUser(true);
    fixture.mode=ScatterUnlessContiguous;
    Path path;
    CHECK(exposed(path)==kIOReturnSuccess);
    uint32_t mib=0;
    CHECK(NativeAdrenoMemory::reservePoolBestEffort(36,16,16,true,&mib)==kIOReturnSuccess && mib==16);
    const size_t poolFree=NativeAdrenoMemory::poolFreeBytes();
    const NativeAdrenoSubmitLocks locks={nullptr,
        [](void *,NativeAdrenoSubmitLock which) {
            if(which==NativeAdrenoSubmitLockMemory) {CHECK(!memoryDepth);++memoryDepth;++memoryTaken;}
        },
        [](void *,NativeAdrenoSubmitLock which) {
            if(which==NativeAdrenoSubmitLockMemory) {CHECK(memoryDepth==1);--memoryDepth;}
        }};
    CHECK(path.execbuf.attachLocks(&locks)==kIOReturnSuccess);
    fixture.zero_physical=[](uint64_t pa,size_t bytes) {
        CHECK(memoryDepth==0);
        CHECK(NativeAdrenoMemory::tierStats().used_bytes>=bytes); // the Tier lock is also free
        zeroed.push_back({pa,bytes});
    };

    uint64_t handle=0;
    configure(0);
    checkCapability(path,false);
    CHECK(allocate(path,kSlab,0,handle)->pooled());
    freeBo(path,handle);
    CHECK(allocate(path,kSlab,NativeAdrenoBoAllocGpuPrivate,handle)->pooled());
    freeBo(path,handle);
    auto stats=NativeAdrenoMemory::tierStats();
    CHECK(has(stats.state,"off") && !stats.mode && !stats.runs && !stats.tested && !stats.free_bytes && !stats.used_bytes);
    CHECK(!stats.refusals && !stats.allocations && zeroed.empty());
    for(auto count:stats.requests) CHECK(count==0);

    configure(1);
    stats=NativeAdrenoMemory::tierStats();
    CHECK(stats.runs==3 && stats.tested==3 && stats.pass_mask==5 && stats.free_bytes==2*kSlab);
    checkCapability(path,true);
    const NativeAdrenoAbiBoAlloc invalid[]={{UINT64_MAX & ~(kPage-1),12,NativeAdrenoBoAllocGpuPrivate},
        {kSlab,12,1|NativeAdrenoBoAllocGpuPrivate}};
    for(const auto &request:invalid) {
        NativeAdrenoAbiBoAllocReply reply{};
        CHECK(path.client.allocBo(&request,&reply)==kIOReturnBadArgument && !reply.handle);
    }
    CHECK(NativeAdrenoMemory::tierStats().free_bytes==2*kSlab && !path.client.liveObjects());
    CHECK(allocate(path,kSlab,0,handle)->pooled());
    const NativeAdrenoAbiBoCpuMap legacyMap{handle};
    NativeAdrenoAbiBoCpuMapReply legacyView{};
    CHECK(path.client.cpuMap(&legacyMap,&legacyView)==kIOReturnSuccess && legacyView.token && legacyView.bytes==kSlab);
    CHECK(path.client.memoryForToken(legacyView.token)==path.client.memoryOf(handle));
    const NativeAdrenoAbiBoCpuUnmap legacyUnmap{handle,legacyView.token,0};
    CHECK(path.client.cpuUnmap(&legacyUnmap)==kIOReturnSuccess);
    freeBo(path,handle);
    CHECK(allocate(path,kPage,0,handle)->pooled());
    freeBo(path,handle);
    CHECK(allocate(path,kSlab-kPage,NativeAdrenoBoAllocGpuPrivate,handle)->pooled());
    freeBo(path,handle);
    CHECK(allocate(path,kSlab,1,handle)->pooled());
    freeBo(path,handle);

    // With the pool-zero optimization disabled, tier zeroing still happens outside both locks.
    NativeAdrenoMemory::setKopt(NativeAdrenoKoptAll & ~NativeAdrenoKoptPoolZero);
    const auto cacheBefore=fixture.cache_calls;
    const auto poolAllocs=w(&native_adreno_p0b_alloc[NativeAdrenoPathPool][0]);
    auto *memory=allocate(path,kSlab+kPage,NativeAdrenoBoAllocGpuPrivate,handle);
    CHECK(memory->tier() && !memory->pooled() && !memory->unmapped() && memory->writeCombined() && !memory->mapping());
    CHECK(memory->bytes()==kSlab+kPage && memory->spanCount()==2);
    CHECK(memory->spans()[0].physical==kRegionLo && memory->spans()[0].bytes==kSlab);
    CHECK(memory->spans()[1].physical==kRegionLo+5*kSlab && memory->spans()[1].offset==kSlab && memory->spans()[1].bytes==kPage);
    CHECK(zeroed.size()==2 && zeroed[0].pa==kRegionLo && zeroed[1].pa==kRegionLo+5*kSlab);
    CHECK(zeroed[0].bytes==kSlab && zeroed[1].bytes==kSlab);
    CHECK(memory->reassertWriteCombined(nullptr)==kIOReturnSuccess);
    checkCpuMapDenied(path,handle);
    testImports(path);
    CHECK(memory->holdForDevice()==kIOReturnSuccess);
    const NativeAdrenoAbiBoFree held{handle};
    CHECK(path.client.freeBo(&held)==kIOReturnBusy && NativeAdrenoMemory::tierStats().free_bytes==0);
    CHECK(memory->retireAfterQuiescence()==kIOReturnSuccess);
    CHECK(w(&native_adreno_p0b_alloc[NativeAdrenoPathPool][0])==poolAllocs && NativeAdrenoMemory::poolFreeBytes()==poolFree);

    uint64_t fallback=0;
    CHECK(allocate(path,kSlab,NativeAdrenoBoAllocGpuPrivate,fallback)->unmapped());
    stats=NativeAdrenoMemory::tierStats();
    CHECK(stats.refusals==1 && stats.allocations==1 && stats.requests[NativeAdrenoTierPrivate]==3);
    CHECK(stats.requests[NativeAdrenoTierLegacySmall]==1 && stats.requests[NativeAdrenoTierLegacyLarge]==1);
    CHECK(stats.requests[NativeAdrenoTierContiguous]==1 && stats.requests[NativeAdrenoTierCpuMap]==1);
    CHECK(stats.requests[NativeAdrenoTierCpuMapDenied]==1);
    freeBo(path,fallback);
    freeBo(path,handle);
    CHECK(NativeAdrenoMemory::tierStats().free_bytes==2*kSlab && fixture.cache_calls==cacheBefore);

    testFullTier(path,poolFree);
    zeroed.clear();
    native_adreno_pool_bypass=1;
    configure(2);
    checkCapability(path,true);
    CHECK(allocate(path,kPage,0,handle)->unmapped());
    freeBo(path,handle);
    memory=allocate(path,kPage,NativeAdrenoBoAllocGpuPrivate,handle);
    CHECK(memory->tier() && memory->spans()[0].physical==kRegionLo && memory->spans()[0].bytes==kPage);
    CHECK(zeroed.size()==1 && zeroed.back().bytes==kSlab);
    const NativeAdrenoAbiBoMap map{handle,Base,3,1,3,0};
    NativeAdrenoAbiBoMapReply mapped{};
    CHECK(path.client.mapBo(&map,&mapped)==kIOReturnSuccess);
    checkCpuMapDenied(path,handle);
    freeBo(path,handle);

    configure(2,0);
    checkCapability(path,false);
    CHECK(allocate(path,kPage,NativeAdrenoBoAllocGpuPrivate,handle)->unmapped());
    freeBo(path,handle);
    stats=NativeAdrenoMemory::tierStats();
    CHECK(has(stats.state,"closed") && stats.tested==3 && !stats.passed && !stats.pass_mask);
    CHECK(!stats.free_bytes && !stats.used_bytes && !stats.allocations && !stats.refusals && zeroed.size()==1);
    for(auto count:stats.requests) CHECK(count==0);

    configure(2,5,smallRuns,false);
    checkCapability(path,false);
    CHECK(has(NativeAdrenoMemory::tierStats().state,"write-combine-disabled"));
    configure(2,5,smallRuns,true,false,0);
    checkCapability(path,false);
    CHECK(has(NativeAdrenoMemory::tierStats().state,"output-width"));
    configure(2,5,smallRuns,true,true);
    checkCapability(path,false);
    CHECK(allocate(path,kPage,NativeAdrenoBoAllocGpuPrivate,handle)->unmapped());
    CHECK(has(NativeAdrenoMemory::tierStats().state,"cached-coherent") && NativeAdrenoMemory::tierStats().allocations==0);
    freeBo(path,handle);
    configure(2);
    const auto liveDescriptors=fixture.live.size();
    const auto metadata=fixture.metadata.size();
    fixture.metadata_fail=true;
    const NativeAdrenoAbiBoAlloc request{kPage,12,NativeAdrenoBoAllocGpuPrivate};
    NativeAdrenoAbiBoAllocReply reply{};
    CHECK(path.client.allocBo(&request,&reply)!=kIOReturnSuccess && !reply.handle);
    fixture.metadata_fail=false;
    CHECK(NativeAdrenoMemory::tierStats().free_bytes==2*kSlab && NativeAdrenoMemory::tierStats().refusals==1);
    CHECK(fixture.live.size()==liveDescriptors && fixture.metadata.size()==metadata && !path.client.liveObjects());
    testModeOneWorkload(path,poolFree);
    testCpuViewLifetime(path);
    testPool2Bo(path);
    std::puts("PASS: tier BoAlloc/BoFree: mode-1 residency through 126 MiB and disconnect, 870 MiB exhausted and reused, "
              "pageable fallback, mode and S8 isolation, CPU-map and import alias denial, GPU map, slab zeroing, metadata rollback, "
              "tier backing pin across late descriptor teardown and concurrent release, and the region0 pool 2 (stage gate, "
              "region1-first segments, region0 zeroing and alias denial, the pool switch, the pool-2-first order and its fallback)");
}
