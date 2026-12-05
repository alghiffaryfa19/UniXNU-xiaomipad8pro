/* SPDX-License-Identifier: MIT */
/* Extension cases use test_userclient's real client, SMMU and CP fixture. */
#ifndef PIANO_A830_ABI_EXTENSIONS_TESTS_H
#define PIANO_A830_ABI_EXTENSIONS_TESTS_H
#include "NativeAdrenoFenceSeq.h"

extern "C" {
extern uint32_t *native_adreno_pass_log,*native_adreno_pipe_log;
extern uint32_t native_adreno_pass_count,native_adreno_pipe_count;
}

static IOReturn abiCall(NativeAdrenoUserClient &client,uint32_t method,const void *input,size_t input_size,
                       void *output=nullptr,size_t output_size=0)
{
    return client.dispatch(method,input,input_size,output,output_size,&ringclock);
}

static uint64_t surfaceGen(NativeAdrenoUserClient &client,uint64_t handle)
{
    const NativeAdrenoAbiSurfaceGenQuery query{handle};
    NativeAdrenoAbiSurfaceGenReply reply{UINT64_MAX};
    CHECK(!abiCall(client,20,&query,sizeof(query),&reply,sizeof(reply)));
    return reply.gen;
}

static void retireManifest(Path &p,uint64_t fence)
{
    const NativeAdrenoAbiWaitFence wait{fence,0};
    CHECK(abiCall(p.client,6,&wait,sizeof(wait))==kIOReturnTimeout);
    complete(uint32_t(fence));
    CHECK(!abiCall(p.client,6,&wait,sizeof(wait)) && !p.execbuf.outstanding());
    CHECK(p.execbuf.stats().references_held==p.execbuf.stats().references_retired);
}

static int abiExtensionsTests()
{
    static_assert(NativeAdrenoMethodSetPriority==17 && NativeAdrenoMethodNote==18 &&
                  NativeAdrenoMethodSubmitManifest==19 && NativeAdrenoMethodGetSurfaceGen==20);
    Path p;
    CHECK(!exposed(p));
    CHECK(!p.client.setScope(NativeAdrenoAbiMaxQueues,Base,ArenaBytes/2));

    const NativeAdrenoAbiDeviceInfo device{0x43050a01,2u<<20,0x100000,0x200000,Base,ArenaBytes,15,3,1,6,1,0};
    CHECK(!p.client.attachDeviceInfo(&device));
    NativeAdrenoAbiDeviceInfo expected_device=device,device_reply{};
    expected_device.va_size=ArenaBytes/2;
    const NativeAdrenoAbiParams expected_params{2,32,36,1,p.client.maxObjectBytes()};
    NativeAdrenoAbiParams params{};
    CHECK(!abiCall(p.client,1,nullptr,0,&params,sizeof(params)) && !memcmp(&params,&expected_params,sizeof(params)));
    CHECK(!abiCall(p.client,15,nullptr,0,&device_reply,sizeof(device_reply)) &&
          !memcmp(&device_reply,&expected_device,sizeof(device_reply)));

    NativeAdrenoAbiPriority prio{5,3};
    NativeAdrenoAbiNote note{1,1,{0xabcd}};
    NativeAdrenoAbiSubmitManifest manifest{};
    const NativeAdrenoAbiSurfaceGenQuery query{1};
    uint64_t reply_bits=0xfedcba9876543210;
    CHECK(abiCall(p.client,17,&prio,sizeof(prio))==kIOReturnUnsupported);
    CHECK(abiCall(p.client,18,&note,sizeof(note))==kIOReturnUnsupported);
    CHECK(abiCall(p.client,19,&manifest,sizeof(manifest),&reply_bits,sizeof(reply_bits))==kIOReturnUnsupported);
    CHECK(abiCall(p.client,20,&query,sizeof(query),&reply_bits,sizeof(reply_bits))==kIOReturnUnsupported);
    for(uint32_t method=17;method<=20;++method)
        CHECK(abiCall(p.client,method,nullptr,99,&reply_bits,0)==kIOReturnUnsupported);
    CHECK(reply_bits==0xfedcba9876543210 && !native_adreno_pass_log && !native_adreno_pipe_log);

    p.client.enableAbiExtensions(true);
    p.execbuf.enableSurfaceGeneration();
    NativeAdrenoAbiParams expected_enabled=expected_params;
    expected_enabled.flags|=8|16;
    CHECK(!abiCall(p.client,1,nullptr,0,&params,sizeof(params)) && !memcmp(&params,&expected_enabled,sizeof(params)));
    CHECK(!abiCall(p.client,15,nullptr,0,&device_reply,sizeof(device_reply)) &&
          !memcmp(&device_reply,&expected_device,sizeof(device_reply)));
    CHECK(p.client.priority().foreground==1 && p.client.priority().background==3);
    CHECK(!abiCall(p.client,17,&prio,sizeof(prio)));
    CHECK(p.client.priority().foreground==5 && p.client.priority().background==3);
    prio={3,0};CHECK(abiCall(p.client,17,&prio,sizeof(prio))==kIOReturnBadArgument);
    prio={0,6};CHECK(abiCall(p.client,17,&prio,sizeof(prio))==kIOReturnBadArgument);
    CHECK(abiCall(p.client,17,&prio,sizeof(prio)-1)==kIOReturnBadArgument);
    CHECK(p.client.priority().foreground==5 && p.client.priority().background==3);
    CHECK(!abiCall(p.client,18,&note,sizeof(note)));
    CHECK(native_adreno_pass_count==1 && native_adreno_pass_log[0]==1 && native_adreno_pass_log[1]==100 &&
          native_adreno_pass_log[2]==0xabcd && native_adreno_pass_log[3]==0);
    note={2,30,{}};note.words[29]=9;
    CHECK(!abiCall(p.client,18,&note,sizeof(note)));
    CHECK(native_adreno_pipe_count==1 && native_adreno_pipe_log[31]==9);
    note.count=31;CHECK(abiCall(p.client,18,&note,sizeof(note))==kIOReturnBadArgument);
    note={3,0,{}};CHECK(abiCall(p.client,18,&note,sizeof(note))==kIOReturnBadArgument);
    CHECK(abiCall(p.client,18,&note,sizeof(note)-1)==kIOReturnBadArgument);
    note={1,0,{}};
    for(unsigned i=0;i<512;++i)CHECK(!abiCall(p.client,18,&note,sizeof(note)));
    CHECK(native_adreno_pass_count==513 && native_adreno_pass_log[0]==0 && native_adreno_pass_log[2]==0);

    const uint64_t ib=allocMapped(p.client,4096,Base);
    CHECK(surfaceGen(p.client,ib)==0);
    const NativeAdrenoAbiBoImport import{0x10000000,8192};
    NativeAdrenoAbiBoAllocReply imported{};
    CHECK(!p.client.importBo(&import,reinterpret_cast<void *>(0x77),&imported));
    CHECK(surfaceGen(p.client,imported.handle)==0);
    NativeAdrenoAbiBoMap map{imported.handle,Base+0x4000,3,0,2,0};
    NativeAdrenoAbiBoMapReply mapped{};
    CHECK(!p.client.mapBo(&map,&mapped));
    uint64_t gen=surfaceGen(p.client,imported.handle);
    CHECK(gen && (gen&UINT32_MAX)==0 && surfaceGen(p.client,0)==0);
    CHECK(abiCall(p.client,20,&query,7,&reply_bits,sizeof(reply_bits))==kIOReturnBadArgument);

    /* Fixed wire sizes hold at 1 and 128 IBs. A 300-IB workload uses 128+128+44, keeping the fence chain. */
    uint64_t last=0;
    auto submit=[&](uint32_t count,uint32_t start) {
        manifest.base.buffer_count=count;
        manifest.base.wait_fence=last;
        ++manifest.manifest_seq;
        for(uint32_t i=0;i<count;++i)manifest.base.buffers[i]={ib,Base+4*(start+i),4};
        NativeAdrenoAbiSubmitReply reply{};
        /* IOKit tunnel payload need not have native C++ alignment. */
        alignas(8) uint8_t wire[sizeof(manifest)+1];
        memcpy(wire+1,&manifest,sizeof(manifest));
        CHECK(!abiCall(p.client,19,wire+1,sizeof(manifest),&reply,sizeof(reply)));
        CHECK(reply.fence==NativeAdrenoNextFence(uint32_t(last)) || !last);
        CHECK(surfaceGen(p.client,imported.handle)==0);
        retireManifest(p,reply.fence);
        const uint64_t next=surfaceGen(p.client,imported.handle);
        CHECK(next>gen);
        gen=next;last=reply.fence;
    };
    manifest.manifest_flags=NativeAdrenoManifestFlagHasManifest|NativeAdrenoManifestFlagComplete|NativeAdrenoManifestFlagHasCpuTags;
    manifest.access_count=40;
    for(auto &access:manifest.accesses)access={imported.handle,0,1|NativeAdrenoAccessFlagWrite,UINT64_C(0x8000000000000012)};
    submit(1,0);
    submit(128,0);
    manifest.manifest_flags&=~NativeAdrenoManifestFlagHasCpuTags;
    manifest.access_count=60;
    const NativeAdrenoAbiSubmitAccessLegacy access{imported.handle,1,1|NativeAdrenoAccessFlagRead};
    auto *payload=reinterpret_cast<uint8_t *>(manifest.accesses);
    for(uint32_t i=0;i<manifest.access_count;++i)memcpy(payload+i*sizeof(access),&access,sizeof(access));
    submit(128,0);submit(128,128);submit(44,256);
    CHECK(p.execbuf.stats().submissions==5 && p.execbuf.stats().completed==5);

    const uint32_t newest=p.ring.lastSubmitted();
    auto reject=[&](size_t bytes,size_t reply_size,IOReturn status=kIOReturnBadArgument) {
        CHECK(abiCall(p.client,19,&manifest,bytes,&reply_bits,reply_size)==status);
        CHECK(p.ring.lastSubmitted()==newest && reply_bits==0xfedcba9876543210 && !p.execbuf.outstanding());
    };
    reject(sizeof(manifest)-1,sizeof(reply_bits));
    reject(sizeof(manifest)+1,sizeof(reply_bits));
    reject(sizeof(manifest),sizeof(reply_bits)-1);
    manifest.base.buffer_count=300;reject(sizeof(manifest),sizeof(reply_bits));
    manifest.base.buffer_count=1;
    manifest.base.buffers[0].iova=Base+ArenaBytes/2;reject(sizeof(manifest),sizeof(reply_bits));
    manifest.base.buffers[0].iova=Base;
    manifest.base.reserved=1;reject(sizeof(manifest),sizeof(reply_bits));
    manifest.base.reserved=0;
    manifest.manifest_flags|=0x80000000u;reject(sizeof(manifest),sizeof(reply_bits));
    manifest.manifest_flags&=~0x80000000u;
    manifest.access_count=61;reject(sizeof(manifest),sizeof(reply_bits));
    manifest.access_count=1;
    const NativeAdrenoAbiSubmitAccessLegacy outside{imported.handle,2,1|NativeAdrenoAccessFlagWrite};
    memcpy(payload,&outside,sizeof(outside));reject(sizeof(manifest),sizeof(reply_bits));
    memcpy(payload,&access,sizeof(access));
    uint32_t cancelled=1;
    p.client.setAllocationCancel(&cancelled);
    reject(sizeof(manifest),sizeof(reply_bits),kIOReturnAborted);
    p.client.setAllocationCancel(nullptr);
    CHECK(surfaceGen(p.client,imported.handle)==gen);

    /* The CP's zero fence is skipped, including for a dependency crossing the wrap. */
    p.ring.seedFence(UINT32_MAX-1);
    last=UINT32_MAX-1;
    submit(1,0);CHECK(last==UINT32_MAX);
    submit(1,0);CHECK(last==1);

    /* A legacy job hangs first. The innocent manifest job retains its IB and original fence through recovery. */
    NativeAdrenoUserClient culprit;
    CHECK(!culprit.open(2,&p.vm,&p.execbuf,&p.ring,32,36));
    CHECK(!culprit.setScope(2*NativeAdrenoAbiMaxQueues,Base+ArenaBytes/2,ArenaBytes/2));
    const auto culprit_ib=allocMapped(culprit,4096,Base+ArenaBytes/2);
    std::vector<uint32_t> replay_store(NativeAdrenoSubmitReplayStoreWords);
    CHECK(!p.execbuf.attachReplayStore(replay_store.data(),replay_store.size()));
    NativeAdrenoAbiSubmit plain{};
    plain.buffer_count=1;plain.buffers[0]={culprit_ib,Base+ArenaBytes/2,4};
    NativeAdrenoAbiSubmitReply hung{},innocent{};
    CHECK(!abiCall(culprit,5,&plain,sizeof(plain),&hung,sizeof(hung)));
    CHECK(!abiCall(p.client,19,&manifest,sizeof(manifest),&innocent,sizeof(innocent)));
    CHECK(innocent.fence==hung.fence+1);
    CHECK(abiCall(p.client,19,&manifest,sizeof(manifest),&reply_bits,sizeof(reply_bits))==kIOReturnBusy);
    NativeAdrenoRangeMask ranges=0;
    CHECK(!p.execbuf.rangesInFlight(uint32_t(last),uint32_t(innocent.fence),&ranges));
    CHECK(ranges==(NativeAdrenoRangeBit(1)|NativeAdrenoRangeBit(2)));
    CHECK(!p.execbuf.halt(nullptr));
    CHECK(surfaceGen(p.client,imported.handle)==0);
    NativeAdrenoSubmitPlan plan{};
    CHECK(!p.execbuf.plan(true,&plan) && plan.mode==NativeAdrenoSubmitPlanReplay);
    CHECK(plan.culprit_range==2 && plan.culprit_fence==hung.fence && plan.fault_ranges==NativeAdrenoRangeBit(2));
    CHECK(plan.replay_ranges==NativeAdrenoRangeBit(1) && plan.first_replay==innocent.fence && plan.replay_jobs==1);
    uint32_t stopped=0,replayed=0;
    CHECK(!p.ring.recover(&stopped,&plan.restart) && stopped==innocent.fence);
    CHECK(!p.execbuf.replay(&replayed) && replayed==1);
    p.execbuf.resume();
    CHECK(surfaceGen(p.client,imported.handle)==0);
    retireManifest(p,innocent.fence);
    CHECK(surfaceGen(p.client,imported.handle)>gen);
    CHECK(!p.execbuf.attachReplayStore(nullptr,0));

    const uint64_t retired_gen=surfaceGen(p.client,imported.handle);
    const NativeAdrenoAbiBoFree free_import{imported.handle};
    CHECK(!p.client.freeBo(&free_import) && surfaceGen(p.client,imported.handle)==0);
    CHECK(!p.client.importBo(&import,reinterpret_cast<void *>(0x77),&imported));
    map.handle=imported.handle;
    CHECK(!p.client.mapBo(&map,&mapped) && surfaceGen(p.client,imported.handle)>retired_gen);
    CHECK(!culprit.releaseAll(&ringclock,0) && !p.client.releaseAll(&ringclock,0));
    CHECK(!p.vm.objectCount() && !p.tables.retireAfterQuiescence() && !p.tables.release() && fixture.live.empty());

    std::puts("PASS: selectors 17–20, default-off wire bytes, bounded Note log, 1/128/300 IBs retired, malformed and cancelled requests, fence wrap, innocent replay, mapped-import generations");
    return 0;
}
#endif
