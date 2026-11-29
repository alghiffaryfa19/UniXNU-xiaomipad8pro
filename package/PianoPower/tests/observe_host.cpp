/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Copyright (c) 2026 Leo Zhang. */
#include <cassert>
#include <cstring>
#include <string>
#include <vector>
#include <array>
#include "../AdspObserve.h"
#include "../../PianoSensors/SensorsFaultObserve.h"
static void put(uint8_t *p,uint32_t v){for(unsigned i=0;i<4;++i)p[i]=uint8_t(v>>(8*i));}
static std::string decode(QcomGlink &g,const uint8_t *p,unsigned n,unsigned tail=0,unsigned length=0x4000) {
    char buffer[65536]={};pianoobserve::Text t={buffer,sizeof buffer};adspobserve::frames(t,g,p,n,tail,length);assert(!t.truncated);return buffer;
}
int main() {
    QcomGlink g={};auto &c=g.channel[0];c.used=1;c.lcid=3;c.rcid=7;c.up=1;c.remote[0].valid=1;c.remote[0].id=9;
    strcpy(c.name,"fastrpcglink-apps-dsp");
    uint8_t packet[128]={};put(packet,9|(3u<<16));put(packet+4,9);put(packet+8,40);
    put(packet+16,1);put(packet+20,2);put(packet+24,0x1234);put(packet+32,4);put(packet+36,0x506);
    put(packet+40,0x9d200000);put(packet+44,3);put(packet+48,4096);
    for(unsigned i=56;i<88;i+=8){put(packet+i,14|(3u<<16));put(packet+i+4,1);}
    auto s=decode(g,packet,88,1672);assert(s.find("padded_end=1728 complete=1")!=std::string::npos);
    assert(s.find("frames=5 walked=88")!=std::string::npos);
    assert(s.find("fastrpc pid=1 tid=2 ctx=4660 handle=4 sc=0x506 addr=0x39d200000 size=4096")!=std::string::npos);
    assert(s.find("iid_valid=1")!=std::string::npos);
    // adsp_apps is audio GPR, not FastRPC: a 72B GPR packet occupies the historical 88B GLINK interval.
    uint8_t audio[88]={};strcpy(c.name,"adsp_apps");
    put(audio,9|(3u<<16));put(audio+4,9);put(audio+8,72);
    put(audio+16,(72u<<8)|(6u<<4));put(audio+20,2|(3u<<8));put(audio+24,2);put(audio+28,2);
    put(audio+32,123);put(audio+36,0x0100100f);memcpy(audio+40,"PRIVATE-AUDIO-PAYLOAD",21);
    s=decode(g,audio,sizeof audio,1672);assert(s.find("padded_end=1760 complete=1")!=std::string::npos);
    assert(s.find("gpr version=0 header_bytes=24 size=72")!=std::string::npos && s.find("opcode=0x100100f valid=1")!=std::string::npos);
    assert(s.find("fastrpc")==std::string::npos && s.find("PRIVATE")==std::string::npos);
    put(audio+16,(100u<<8)|(6u<<4));s=decode(g,audio,sizeof audio);assert(s.find("valid=0")!=std::string::npos);
    strcpy(c.name,"fastrpcglink-apps-dsp");
    // Wrapped pending bytes copy is decoded with original circular offsets, not linear indices.
    uint8_t ring[128]={},linear[88];for(unsigned i=0;i<88;++i)ring[(112+i)%128]=packet[i];
    for(unsigned i=0;i<88;++i)linear[i]=ring[(112+i)%128];
    s=decode(g,linear,88,112,128);assert(s.find("padded_end=40 complete=1")!=std::string::npos);
    // Every truncation and a malicious chunk/count must stop without interpreting bytes outside the captured head.
    for(unsigned n=0;n<=88;++n)decode(g,packet,n);
    put(packet+8,0xffffffff);s=decode(g,packet,88);assert(s.find("complete=0")!=std::string::npos);
    put(packet,5|(3u<<16));put(packet+4,0xffffffff);decode(g,packet,88);
    put(packet,10);s=decode(g,packet,88);assert(s.find("unknown-opcode")!=std::string::npos);
    // Protocol header disclosure stops before private application data.
    strcpy(c.name,"PMIC_RTR_ADSP_APPS");memset(packet,0,sizeof packet);put(packet,9|(3u<<16));put(packet+8,48);
    put(packet+16,0x800b);put(packet+20,1);put(packet+24,0x11);memcpy(packet+28,"PRIVATE-CALIBRATION",19);
    s=decode(g,packet,64);assert(s.find("PRIVATE")==std::string::npos);assert(s.find("raw_protocol_header=0b8000000100000011000000\n")!=std::string::npos);
    strcpy(c.name,"IPCRTR");put(packet+8,48);put(packet+16,1);put(packet+20,1);put(packet+36,7);
    s=decode(g,packet,64);assert(s.find("PRIVATE")==std::string::npos);
    // All six channels and every local/remote slot fit without silently truncating the owner snapshot.
    for(auto &ch:g.channel){memset(ch.name,'x',sizeof ch.name);ch.intent_count=24;}
    char output[65536]={};pianoobserve::Text t={output,sizeof output};adspobserve::owner(t,g);assert(!t.truncated);
    assert(std::string(output).find("remote channel=5 index=47")!=std::string::npos);
    char tiny[8]={};pianoobserve::Text shortText={tiny,sizeof tiny};shortText.add("012345678901234");assert(shortText.truncated&&tiny[7]==0);
    // SMEM: only the requested partition, distinguish item absence/short/corrupt and bound every metadata load.
    std::vector<uint8_t> smem(0x4000);auto rd=[&](uint32_t at){assert(!(at&3)&&uint64_t(at)+4<=smem.size());return atr32(smem.data()+at);};
    auto w=[&](uint32_t at,uint32_t value){put(smem.data()+at,value);};
    w(0x3000,0x434f5424);w(0x3004,1);w(0x3008,1);w(0x3020,0x1000);w(0x3024,0x1000);w(0x302c,2u<<16);w(0x3030,8);
    w(0x1000,0x54525024);w(0x1004,2u<<16);w(0x1008,0x1000);w(0x100c,32+16+40);w(0x1010,0x1000);
    w(0x1020,(443u<<16)|0xa5a5);w(0x1024,40);
    w(0x1030,0x504d5324);w(0x1034,0x101);w(0x1038,2);w(0x103c,(1u<<16)|1);w(0x1040,1);
    memcpy(smem.data()+0x1044,"slave-kernel",13);w(0x1054,3);
    auto item=adspobserve::findItem(rd,0x4000,0,2,443);assert(!item.status&&item.offset==0x1030&&item.size==40);
    memset(output,0,sizeof output);pianoobserve::Text st={output,sizeof output};adspobserve::smp(st,rd,item,443);
    assert(std::string(output).find("value=0x3 fatal=1 ready=1")!=std::string::npos);
    assert(adspobserve::findItem(rd,0x4000,0,2,429).status==-7);
    const auto before=smem;adspobserve::findItem(rd,0x4000,0,2,443);assert(smem==before);
    w(0x100c,0xffffffff);assert(adspobserve::findItem(rd,0x4000,0,2,443).status==-4);
    // Sleep statistics: the private APPS/ADSP partition (adsp 606, adsp_island 613 absent) and the global one (apss 631 awake,
    // gpu 609 asleep now, display 610 too short); a host without a partition is named so; nothing is written.
    {
        std::vector<uint8_t> ss(0x5000);
        auto srd=[&](uint32_t at){assert(!(at&3)&&uint64_t(at)+4<=ss.size());return atr32(ss.data()+at);};
        auto sw=[&](uint32_t at,uint32_t value){put(ss.data()+at,value);};
        auto stat=[&](uint32_t at,const char *type,uint32_t count,uint64_t entered,uint64_t left,uint64_t acc){
            sw(at,atr32(reinterpret_cast<const uint8_t *>(type)));sw(at+4,count);sw(at+8,uint32_t(entered));sw(at+12,uint32_t(entered>>32));
            sw(at+16,uint32_t(left));sw(at+20,uint32_t(left>>32));sw(at+24,uint32_t(acc));sw(at+28,uint32_t(acc>>32));};
        sw(0x4000,0x434f5424);sw(0x4004,1);sw(0x4008,2);
        sw(0x4020,0x1000);sw(0x4024,0x1000);sw(0x402c,2u<<16);sw(0x4030,8);                     // APPS (0) / ADSP (2)
        sw(0x4050,0x2000);sw(0x4054,0x1000);sw(0x405c,0xfffeu|(0xfffeu<<16));sw(0x4060,8);      // the global partition
        sw(0x1000,0x54525024);sw(0x1004,2u<<16);sw(0x1008,0x1000);sw(0x100c,32+16+32);sw(0x1010,0x1000);
        sw(0x1020,(606u<<16)|0xa5a5);sw(0x1024,32);stat(0x1030,"adsp",7,1000,2000,19200ull*1500);
        sw(0x2000,0x54525024);sw(0x2004,0xfffeu|(0xfffeu<<16));sw(0x2008,0x1000);sw(0x200c,32+3*48-16);sw(0x2010,0x1000);
        sw(0x2020,(631u<<16)|0xa5a5);sw(0x2024,32);stat(0x2030,"apss",3,5000,6000,(1ull<<32)+19200);
        sw(0x2050,(609u<<16)|0xa5a5);sw(0x2054,32);stat(0x2060,"gpu ",9,96000,90000,19200ull*20);
        sw(0x2080,(610u<<16)|0xa5a5);sw(0x2084,16);
        const auto ssBefore=ss;
        memset(output,0,sizeof output);pianoobserve::Text sleep={output,sizeof output};
        adspobserve::sleepStats(sleep,srd,0x5000,96000+19200*4);
        assert(ss==ssBefore&&!sleep.truncated);s=output;
        assert(s.find("subsys name=adsp item=606 host=private status=ok type=adsp count=7 last_entered=1000 last_exited=2000 "
                      "accumulated=28800000 accumulated_ms=1500 asleep_now=0 asleep_for_ms=0 stable=1\n")!=std::string::npos);
        assert(s.find("subsys name=adsp_island item=613 host=private status=absent rc=-7 bytes=0\n")!=std::string::npos);
        assert(s.find("subsys name=cdsp item=607 host=private status=no-partition rc=-2 bytes=0\n")!=std::string::npos);
        assert(s.find("subsys name=apss item=631 host=global status=ok type=apss count=3 last_entered=5000 last_exited=6000 "
                      "accumulated=4294986496 accumulated_ms=223697 asleep_now=0 asleep_for_ms=0 stable=1\n")!=std::string::npos);
        assert(s.find("subsys name=gpu item=609 host=global status=ok type=gpu. count=9 last_entered=96000 last_exited=90000 "
                      "accumulated=384000 accumulated_ms=20 asleep_now=1 asleep_for_ms=4 stable=1\n")!=std::string::npos);
        assert(s.find("subsys name=display item=610 host=global status=short rc=0 bytes=16\n")!=std::string::npos);
        unsigned lines=0;for(char ch:s)lines+=ch=='\n';assert(lines==sizeof adspobserve::kSleepStats/sizeof adspobserve::kSleepStats[0]);
        // a corrupt partition and random memory: every line still ends, nothing outside the buffer is read (the lambda asserts)
        sw(0x100c,0xffffffff);memset(output,0,sizeof output);pianoobserve::Text bad2={output,sizeof output};
        adspobserve::sleepStats(bad2,srd,0x5000,0);assert(std::string(output).find("name=adsp item=606 host=private status=read-error rc=-4")!=std::string::npos);
        uint32_t r2=91;auto n2=[&](){r2^=r2<<13;r2^=r2>>17;r2^=r2<<5;return r2;};
        for(unsigned i=0;i<300;++i){for(unsigned at=0;at<ss.size();at+=4)sw(at,n2());
            sw(0x4000,0x434f5424);sw(0x4004,1);sw(0x4008,2);
            char scratch[4096]={};pianoobserve::Text ft2={scratch,sizeof scratch};adspobserve::sleepStats(ft2,srd,0x5000,n2());assert(!ft2.truncated);}
    }
    // Fuzz malformed table/packet metadata under ASan/UBSan: no out-of-range reads or unbounded traversal.
    uint32_t random=27;auto next=[&](){random^=random<<13;random^=random>>17;random^=random<<5;return random;};
    for(unsigned i=0;i<4000;++i){for(auto &b:packet)b=uint8_t(next());decode(g,packet,next()%129);}
    for(unsigned i=0;i<1000;++i){for(unsigned at=0;at<smem.size();at+=4)w(at,next());adspobserve::findItem(rd,0x4000,0,2,443);}
    // Real register geometry and non-fixed slot resolution, with a read allowlist. No write callback exists.
    std::array<uint32_t,0x100000/4> regs={};regs[0x20/4]=128;regs[0x24/4]=(6u<<28)|80;
    uint16_t sids[4]={0x1003,0x1083,0x1043,0x1063};
    for(unsigned i=0;i<4;++i){regs[(0x800+4*(21+i))/4]=0x80000000|sids[i];regs[(0xc00+4*(21+i))/4]=75-i;regs[((128+75-i)*4096+0x58)/4]=i+1;}
    auto regRead=[&](uint32_t at){assert(!(at&3)&&at<0x100000);assert(at!=0x68&&at!=0x70);return regs[at/4];};
    const auto oldRegs=regs;memset(output,0,sizeof output);pianoobserve::Text ft={output,sizeof output};sensorsobserve::faults(ft,regRead,0x100000,sids);
    assert(regs==oldRegs&&!ft.truncated);s=output;assert(s.find("sid=0x1083 slot=22")!=std::string::npos);assert(s.find("bank=72")!=std::string::npos);
    regs[0x24/4]=0xffffffff;memset(output,0,sizeof output);pianoobserve::Text bad={output,sizeof output};sensorsobserve::faults(bad,regRead,0x100000,sids);
    assert(std::string(output).find("unsupported-geometry")!=std::string::npos);
    puts("observe_host: PASS (bounded frames, private payload omission, fresh SMEM bounds, dynamic routes/faults, no mutation)");
}
