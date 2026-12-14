/* Independent candidate scalar frame reference; not LLVM code generation. */
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define N 128
#define REQUIRE(x) do { if (!(x)) { fprintf(stderr,"failed at %d\n",__LINE__); exit(1); } } while (0)
typedef struct { uint8_t id, kind; uint32_t offset; } Slot;
typedef struct { Slot slots[N]; unsigned n; bool scratch; uint32_t scratch_offset, size; } Frame;
static uint32_t width(uint8_t k) { return k == 0 ? 1u : 8u; }
static bool round_up(uint32_t x,uint32_t a,uint32_t *out) {
    uint32_t r=x%a, p=r ? a-r : 0;
    if (x>UINT32_MAX-p) return false;
    *out=x+p; return true;
}
static bool pack(const uint8_t *k,unsigned n,bool scratch,uint32_t cap,Frame *out) {
    if(n>N) return false;
    Frame f={0}; uint32_t cur=0; f.n=n; f.scratch=scratch;
    for(unsigned i=0;i<n;i++) {
        if(k[i]>2) return false;
        uint32_t w=width(k[i]), off;
        if(!round_up(cur,w,&off)||off>UINT32_MAX-w) return false;
        f.slots[i]=(Slot){(uint8_t)i,k[i],off}; cur=off+w;
    }
    if(scratch) {
        if(!round_up(cur,8,&f.scratch_offset)||f.scratch_offset>UINT32_MAX-8) return false;
        cur=f.scratch_offset+8;
    }
    if(!round_up(cur,16,&f.size)||f.size>cap) return false;
    *out=f; return true;
}
/* Independent oracle uses widened per-byte occupancy and rejects duplicate bytes. */
static bool reserve(uint32_t off,uint32_t w,uint32_t size,uint32_t *bytes,unsigned *count,uint64_t *used) {
    uint64_t end=(uint64_t)off+w;
    if(off%w||end>size||end>UINT32_MAX) return false;
    for(uint32_t j=0;j<w;j++) {
        uint32_t p=off+j;
        for(unsigned t=0;t<*count;t++) if(bytes[t]==p) return false;
        bytes[(*count)++]=p;
    }
    if(end>*used) *used=end;
    return true;
}
static bool verify(const uint8_t *k,unsigned n,bool scratch,uint32_t cap,const Frame *f) {
    if(n>N||f->n!=n||f->scratch!=scratch||f->size>cap||f->size%16) return false;
    uint32_t bytes[N*8+8]; unsigned count=0; uint64_t used=0;
    for(unsigned i=0;i<n;i++) {
        Slot s=f->slots[i];
        if(k[i]>2||s.id!=i||s.kind!=k[i]||!reserve(s.offset,width(k[i]),f->size,bytes,&count,&used)) return false;
    }
    if(scratch&&!reserve(f->scratch_offset,8,f->size,bytes,&count,&used)) return false;
    return (uint64_t)f->size-used<16;
}
int main(void) {
    uint64_t seq=0,cases=0,accepted=0,rejected=0,mutants=0;
    uint8_t k[N]={0}; unsigned power=1;
    for(unsigned n=0;n<=7;n++,power*=3) for(unsigned code=0;code<power;code++) {
        unsigned c=code; for(unsigned i=0;i<n;i++){k[i]=(uint8_t)(c%3);c/=3;} seq++;
        for(unsigned sc=0;sc<2;sc++) {
            bool scratch=sc!=0; uint32_t offsets[N],cursor=0,so=0;
            for(unsigned i=0;i<n;i++){uint32_t w=width(k[i]);while(cursor%w)cursor++;offsets[i]=cursor;cursor+=w;}
            if(scratch){while(cursor%8)cursor++;so=cursor;cursor+=8;}while(cursor%16)cursor++;
            uint32_t caps[4]={0,cursor?cursor-1:0,cursor,cursor+1};
            for(unsigned ci=0;ci<4;ci++) {
                Frame f={0},bad; uint32_t cap=caps[ci]; cases++;
                bool ok=pack(k,n,scratch,cap,&f); REQUIRE(ok==(cursor<=cap));
                if(!ok){rejected++;continue;} accepted++;
                REQUIRE(f.size==cursor&&(!scratch||f.scratch_offset==so));
                for(unsigned i=0;i<n;i++) REQUIRE(f.slots[i].offset==offsets[i]);
                REQUIRE(verify(k,n,scratch,cap,&f));
                bad=f;bad.size+=16; REQUIRE(!verify(k,n,scratch,UINT32_MAX,&bad));mutants++;
                if(n){bad=f;bad.slots[0].offset=UINT32_MAX;REQUIRE(!verify(k,n,scratch,UINT32_MAX,&bad));mutants++;}
                if(n>1){bad=f;bad.slots[1].offset=bad.slots[0].offset;REQUIRE(!verify(k,n,scratch,cap,&bad));mutants++;}
                if(scratch){bad=f;bad.scratch=false;REQUIRE(!verify(k,n,scratch,cap,&bad));mutants++;}
            }
        }
    }
    memset(k,1,sizeof(k));Frame max={0};uint32_t out;
    REQUIRE(pack(k,N,true,1040,&max)&&max.size==1040&&verify(k,N,true,1040,&max));
    REQUIRE(!pack(k,N,true,1039,&max)); REQUIRE(!round_up(UINT32_MAX,16,&out));
    REQUIRE(seq==3280&&cases==26240&&accepted==13122&&rejected==13118&&mutants==45902);
    printf("sequences=%llu configurations=%llu accepted=%llu rejected=%llu mutants=%llu max_frame=1040\n",(unsigned long long)seq,(unsigned long long)cases,(unsigned long long)accepted,(unsigned long long)rejected,(unsigned long long)mutants);
    return 0;
}
