/* Standalone x86-64 instruction reference; not compiler-generated Atto code. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"failed line %d\n",__LINE__); exit(1); } } while (0)
int main(void) {
    uint64_t checks=0;
    const uint64_t olds[]={0,UINT64_MAX,UINT64_C(0xabcdef1234567890),UINT64_C(0x8000000000000000)};
    for(unsigned j=0;j<sizeof(olds)/sizeof(olds[0]);j++) for(unsigned b=0;b<256;b++) {
        uint64_t partial=olds[j], zext=olds[j]; uint8_t byte=(uint8_t)b;
        __asm__ volatile("movb %1, %b0" : "+q"(partial) : "q"(byte));
        __asm__ volatile("movzbq %1, %0" : "=r"(zext) : "m"(byte));
        CHECK(partial==((olds[j]&~UINT64_C(255))|b)); checks++;
        CHECK(zext==b); checks++;
        uint8_t out[3]={0x55,0,0xaa};
        __asm__ volatile("movb %b1, %0" : "=m"(out[1]) : "q"(zext));
        CHECK(out[0]==0x55&&out[1]==b&&out[2]==0xaa); checks++;
    }
    for(unsigned j=0;j<sizeof(olds)/sizeof(olds[0]);j++) for(unsigned w=0;w<65536;w++) {
        uint64_t v=olds[j]; uint32_t word=(uint32_t)(w*UINT32_C(65537));
        __asm__ volatile("movl %1, %k0" : "+r"(v) : "r"(word));
        CHECK(v==word); checks++;
    }
    CHECK(checks==265216); printf("x86_register_checks=%llu\n",(unsigned long long)checks);
    return 0;
}
