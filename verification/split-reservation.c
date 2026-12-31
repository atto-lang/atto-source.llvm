/* HOST_ONLY: charge before malloc, refund only after failure/free. */
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
enum { A=8, N=25000, AC=32, GC=64, PC=96 };
static pthread_mutex_t mu=PTHREAD_MUTEX_INITIALIZER;
static size_t a[A],g[2],p,accepted,denied,failed,freed;
static void verify(void){size_t sums[2]={0,0};for(size_t i=0;i<A;i++){assert(a[i]<=AC);sums[i%2]+=a[i];}assert(sums[0]==g[0]&&sums[1]==g[1]&&g[0]<=GC&&g[1]<=GC&&p==g[0]+g[1]&&p<=PC);}
static int reserve(size_t i,size_t n){assert(!pthread_mutex_lock(&mu));int ok=n<=AC-a[i]&&n<=GC-g[i%2]&&n<=PC-p;if(ok){a[i]+=n;g[i%2]+=n;p+=n;accepted++;}else denied++;verify();assert(!pthread_mutex_unlock(&mu));return ok;}
static void refund(size_t i,size_t n,int failure){assert(!pthread_mutex_lock(&mu));assert(a[i]>=n&&g[i%2]>=n&&p>=n);a[i]-=n;g[i%2]-=n;p-=n;if(failure)failed++;else freed++;verify();assert(!pthread_mutex_unlock(&mu));}
static void *worker(void *arg){size_t i=*(size_t*)arg;for(size_t k=0;k<N;k++){size_t n=1+k%32;if(!reserve(i,n))continue;void *b=k%7==0?NULL:malloc(n);if(!b){refund(i,n,1);continue;}memset(b,0xa5,n);assert(((unsigned char*)b)[n-1]==0xa5);free(b);refund(i,n,0);}return NULL;}
int main(void){assert(reserve(0,32));assert(reserve(2,32));assert(reserve(1,32));assert(!reserve(4,1));assert(!reserve(3,1));refund(0,32,1);refund(2,32,1);refund(1,32,1);pthread_t t[A];size_t ids[A];for(size_t i=0;i<A;i++){ids[i]=i;assert(!pthread_create(&t[i],NULL,worker,&ids[i]));}for(size_t i=0;i<A;i++)assert(!pthread_join(t[i],NULL));verify();assert(p==0&&accepted==failed+freed&&accepted+denied==A*N+5);printf("PASS attempts=%u freed=%zu failed=%zu denied=%zu live=%zu\n",A*N+5,freed,failed,denied,p);}
