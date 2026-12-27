// Exercise the real shared-latch handler. A new engine stalled during a
// retry must not inherit another selector's accumulated timeout history.
#include "kern_xelp_video_irq.hpp"
#include <cassert>
#include <initializer_list>

struct Bank {
    uint32_t mask[3]={0x120000,0x340000,0x560000};
    uint32_t stalled=0, selected=0, snapshot=0;
    uint64_t time=0;
    bool locked=false;
    uint64_t now(){return time+=10000;}
    uint32_t read(uint32_t reg) {
        if(reg==0x190064) {
            if(stalled&selected)return 0;
            assert(selected==1 || selected==4 || selected==0x80000000U);
            return selected==1?0x80010001U:selected==4?0x80210001U:0x80020001U;
        }
        if(reg==0x1900a8)return mask[0];
        if(reg==0x1900ac)return mask[1];
        assert(reg==0x1900d0);return mask[2];
    }
    void write(uint32_t reg,uint32_t value) {
        assert(locked);
        if(reg==0x190074)selected=value;
        else if(reg==0x190064)assert(value==0x80000000U);
        else if(reg==0x19001c){assert(value==snapshot);locked=false;}
        else if(reg==0x1900a8)mask[0]=value;
        else if(reg==0x1900ac)mask[1]=value;
        else {assert(reg==0x1900d0);mask[2]=value;}
    }
};

int main(){
    for(bool resolveOld:{false,true})for(bool timer:{false,true}) {
        Bank io;
        XELPVideoIRQ::State state;
        auto serve=[&](uint32_t snapshot,bool retry,uint64_t expected){
            io.snapshot=snapshot;io.locked=true;uint64_t events=0;
            XELPVideoIRQ::service(io,state,snapshot,events,retry);
            assert(!io.locked && events==expected);
        };
        io.stalled=1;
        serve(1,false,0);
        for(unsigned ms:{2U,4U,8U,16U,32U,64U,100U,100U}){
            serve(0,true,0);assert(state.delayMS==ms);
        }
        // Healthy VECS traffic must not undo the backoff of a stuck VCS0.
        serve(0x80000000U,false,32);assert(state.delayMS==100);
        io.stalled=resolveOld?4:5;
        serve(4,timer,timer && resolveOld?8:0);
        assert(state.delayMS==1);
        assert(state.pending==((timer && resolveOld)?4U:5U));
        assert(io.mask[1]==0x34ffff);
        io.stalled=0;
        serve(0,true,timer && resolveOld?16:24);
        assert(!state.pending && state.delayMS==1);
        assert(io.mask[0]==0x120000 && io.mask[1]==0x340000);
    }
}
