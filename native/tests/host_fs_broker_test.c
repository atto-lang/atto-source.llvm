#define _GNU_SOURCE
#include "atto/host_fs_broker.h"
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <pthread.h>
#include <stdatomic.h>
#include <unistd.h>
static void put_file(const char *p, const char *s) {
    int fd=open(p,O_WRONLY|O_CREAT|O_TRUNC|O_CLOEXEC,0600); assert(fd>=0);
    assert(write(fd,s,strlen(s))==(ssize_t)strlen(s)); assert(close(fd)==0);
}
static void expect_file(const char *p,const char *expected) {
    char data[64]={0}; int fd=open(p,O_RDONLY|O_CLOEXEC); assert(fd>=0);
    ssize_t n=read(fd,data,sizeof(data)-1); assert(n==(ssize_t)strlen(expected));
    assert(memcmp(data,expected,(size_t)n)==0); assert(close(fd)==0);
}
static void join_path(char *out, size_t capacity, const char *parent, const char *leaf) {
    const size_t n = strlen(parent), m = strlen(leaf);
    assert(n + 1u + m + 1u <= capacity);
    memcpy(out, parent, n);
    out[n] = '/';
    memcpy(out + n + 1u, leaf, m + 1u);
}
typedef struct revoke_reader {
    atto_fs_broker *broker;
    atomic_int reads; /* macOS has no pthread_barrier */
    int saw_revoke;
} revoke_reader;

static void *revoke_reader_run(void *arg) {
    revoke_reader *r = (revoke_reader *)arg;
    for (;;) {
        unsigned char bytes[32] = {0};
        size_t used = 99u;
        const int code = atto_fs_broker_read(r->broker, 42u, 17u,
                                              "data/input.txt", bytes, sizeof(bytes), &used);
        if (code == -EACCES) {
            r->saw_revoke = (used == 0u);
            return NULL;
        }
        assert(code == 0 && used == 11u && memcmp(bytes, "secret-data", used) == 0);
        atomic_fetch_add(&r->reads, 1);
    }
}
int main(void) {
    char base[]="/tmp/atto-fs-broker-XXXXXX"; assert(mkdtemp(base));
    char root[512], data[512], out[512], input[512], copy[512], outside[512], linkpath[512], alias[512], restricted[512];
    join_path(root,sizeof(root),base,"root"); assert(mkdir(root,0700)==0);
    join_path(data,sizeof(data),root,"data"); assert(mkdir(data,0700)==0);
    join_path(out,sizeof(out),root,"out"); assert(mkdir(out,0700)==0);
    join_path(input,sizeof(input),data,"input.txt"); put_file(input,"secret-data");
    join_path(copy,sizeof(copy),out,"copy.txt");
    join_path(outside,sizeof(outside),base,"outside.txt"); put_file(outside,"outside");
    join_path(linkpath,sizeof(linkpath),root,"data/escape.txt"); assert(symlink(outside,linkpath)==0);
    join_path(alias,sizeof(alias),root,"data/alias.txt"); assert(link(outside,alias)==0);
    join_path(restricted,sizeof(restricted),root,"data/blocked.txt"); put_file(restricted,"blocked");

    atto_fs_policy policy={"data", "out", "data/blocked.txt", "out/locked.txt",42u,17u};
    atto_fs_broker broker; assert(atto_fs_broker_init(&broker,root,&policy)==0);
    unsigned char output[128]={0}; size_t nread=999;
    assert(atto_fs_broker_read(&broker,42,17,"data/input.txt",output,sizeof(output),&nread)==0);
    assert(nread==11 && memcmp(output,"secret-data",11)==0);
    assert(atto_fs_broker_write(&broker,42,17,"out/copy.txt",output,nread)==0);
    expect_file(copy,"secret-data");
    /* Cross-tenant/epoch attempts fail before any I/O. */
    assert(atto_fs_broker_read(&broker,43,17,"data/input.txt",output,sizeof(output),&nread)==-EACCES && nread==0);
    assert(atto_fs_broker_write(&broker,42,18,"out/copy.txt",(const unsigned char*)"BAD",3)==-EACCES);
    expect_file(copy,"secret-data");
    /* Narrow read vs write scopes; deny override; non-prefix match. */
    assert(atto_fs_broker_read(&broker,42,17,"out/copy.txt",output,sizeof(output),&nread)==-EACCES);
    assert(atto_fs_broker_write(&broker,42,17,"data/input.txt",(const unsigned char*)"BAD",3)==-EACCES);
    assert(atto_fs_broker_read(&broker,42,17,"data/blocked.txt",output,sizeof(output),&nread)==-EACCES);
    assert(atto_fs_broker_write(&broker,42,17,"out/locked.txt",(const unsigned char*)"BAD",3)==-EACCES);
    assert(atto_fs_broker_read(&broker,42,17,"data2/file",output,sizeof(output),&nread)==-EACCES);
    /* A file system may ignore case, so a deny does too. A folder is not a file. */
    assert(atto_fs_broker_read(&broker,42,17,"data/BLOCKED.txt",output,sizeof(output),&nread)==-EACCES);
    assert(atto_fs_broker_write(&broker,42,17,"out/Locked.txt",(const unsigned char*)"BAD",3)==-EACCES);
    assert(atto_fs_broker_read(&broker,42,17,"data/blocked.txt2",output,sizeof(output),&nread)==-ENOENT);
    assert(atto_fs_broker_read(&broker,42,17,"data",output,sizeof(output),&nread)==-EISDIR);
    assert(atto_fs_broker_write(&broker,42,17,"out",(const unsigned char*)"BAD",3)==-EISDIR);
    /* Escape probes must never reach outside root. */
    assert(atto_fs_broker_read(&broker,42,17,"data/escape.txt",output,sizeof(output),&nread)!=0);
    assert(atto_fs_broker_read(&broker,42,17,"data/alias.txt",output,sizeof(output),&nread)!=0);
    assert(atto_fs_broker_read(&broker,42,17,"data/../outside.txt",output,sizeof(output),&nread)==-EINVAL);
    assert(atto_fs_broker_read(&broker,42,17,"/etc/passwd",output,sizeof(output),&nread)==-EINVAL);
    assert(atto_fs_broker_write(&broker,42,17,"out/../outside.txt",(const unsigned char*)"BAD",3)==-EINVAL);
    expect_file(outside,"outside");
    /* A forbidden symlink at the write target must not modify its target. */
    char out_link[512]; join_path(out_link,sizeof(out_link),root,"out/escape.txt");
    assert(symlink(outside,out_link)==0);
    assert(atto_fs_broker_write(&broker,42,17,"out/escape.txt",(const unsigned char*)"BAD",3)!=0);
    expect_file(outside,"outside");
    /* Nor one on the way to it, and both are told apart from a file that is missing. */
    char up[512]; join_path(up,sizeof(up),root,"out/up"); assert(symlink("../..",up)==0);
    assert(atto_fs_broker_write(&broker,42,17,"out/up/outside.txt",(const unsigned char*)"BAD",3)==-ELOOP);
    assert(atto_fs_broker_read(&broker,42,17,"data/escape.txt",output,sizeof(output),&nread)==-ELOOP);
    assert(atto_fs_broker_read(&broker,42,17,"data/none/input.txt",output,sizeof(output),&nread)==-ENOENT);
    assert(atto_fs_broker_read(&broker,42,17,"data/input.txt/more",output,sizeof(output),&nread)==-ENOTDIR);
    /* And two folders down. */
    char deep[512]; join_path(deep,sizeof(deep),data,"a"); assert(mkdir(deep,0700)==0);
    join_path(deep,sizeof(deep),data,"a/b"); assert(mkdir(deep,0700)==0);
    join_path(deep,sizeof(deep),data,"a/b/c.txt"); put_file(deep,"deep");
    assert(atto_fs_broker_read(&broker,42,17,"data/a/b/c.txt",output,sizeof(output),&nread)==0 && nread==4);
    /* Also through a folder that may be entered but not listed. */
    join_path(deep,sizeof(deep),data,"a"); assert(chmod(deep,0100)==0);
    assert(atto_fs_broker_read(&broker,42,17,"data/a/b/c.txt",output,sizeof(output),&nread)==0 && nread==4);
    assert(chmod(deep,0700)==0);
    expect_file(outside,"outside");
    /* Actively race symlink replacement against the trusted openat2 reader.
     * A successful read must be solely from the in-root regular file. */
    char race[512], staged[512];
    join_path(race,sizeof(race),data,"race.txt");
    join_path(staged,sizeof(staged),data,"race-staged.txt");
    pid_t race_child = fork(); assert(race_child >= 0);
    if (race_child == 0) {
        for (int k=0; k<300; ++k) {
            (void)unlink(race);
            if ((k & 1) == 0) { if (symlink(outside,race)!=0) _exit(2); }
            else {
                put_file(staged,"inside");
                if (rename(staged,race)!=0) _exit(3);
            }
        }
        _exit(0);
    }
    for (int k=0; k<600; ++k) {
        unsigned char observed[16]={0}; size_t size=0;
        const int rc=atto_fs_broker_read(&broker,42,17,"data/race.txt",observed,sizeof(observed),&size);
        if (rc==0) assert(size==6 && memcmp(observed,"inside",6)==0);
    }
    int race_status=0;
    assert(waitpid(race_child,&race_status,0)==race_child);
    assert(WIFEXITED(race_status) && WEXITSTATUS(race_status)==0);
    unsigned char final_bytes[16]={0}; size_t final_count=0;
    assert(atto_fs_broker_read(&broker,42,17,"data/race.txt",final_bytes,sizeof(final_bytes),&final_count)==0);
    assert(final_count==6 && memcmp(final_bytes,"inside",6)==0);
    expect_file(outside,"outside");
    /* Atomic replacement does not mutate old inode contents outside the root. */
    char external_copy[512]; join_path(external_copy,sizeof(external_copy),base,"old-inode.txt");
    assert(link(copy,external_copy)==0);
    assert(atto_fs_broker_write(&broker,42,17,"out/copy.txt",(const unsigned char*)"NEW",3)==-EACCES);
    expect_file(copy,"secret-data"); expect_file(external_copy,"secret-data");
    assert(unlink(external_copy)==0);
    assert(atto_fs_broker_write(&broker,42,17,"out/copy.txt",(const unsigned char*)"NEW",3)==0);
    expect_file(copy,"NEW");
    /* Root descriptor is pinned after rename; replacement symlink is ignored. */
    char renamed[512]; join_path(renamed,sizeof(renamed),base,"renamed");
    assert(rename(root,renamed)==0);
    assert(symlink(base,root)==0);
    assert(atto_fs_broker_read(&broker,42,17,"data/input.txt",output,sizeof(output),&nread)==0);
    /* Host-controlled generation revocation serializes against in-flight I/O.
     * Denied post-revocation writes do not modify an already committed file. */
    revoke_reader watcher = {&broker, 0, 0};
    pthread_t reader;
    assert(pthread_create(&reader,NULL,revoke_reader_run,&watcher)==0);
    while (atomic_load(&watcher.reads) == 0) (void)usleep(100);
    assert(atto_fs_broker_revoke(&broker,43,17)==-EACCES);
    assert(atto_fs_broker_revoke(&broker,42,18)==-EACCES);
    assert(atto_fs_broker_revoke(&broker,42,17)==0);
    assert(pthread_join(reader,NULL)==0);
    assert(watcher.saw_revoke == 1);
    assert(atto_fs_broker_revoke(&broker,42,17)==-EACCES);
    assert(atto_fs_broker_read(&broker,42,17,"data/input.txt",output,sizeof(output),&nread)==-EACCES && nread==0);
    assert(atto_fs_broker_write(&broker,42,17,"out/copy.txt",(const unsigned char*)"BAD",3)==-EACCES);
    char renamed_copy[512]; join_path(renamed_copy,sizeof(renamed_copy),renamed,"out/copy.txt");
    expect_file(renamed_copy,"NEW");
    atto_fs_broker_close(&broker);
    assert(atto_fs_broker_read(&broker,42,17,"data/input.txt",output,sizeof(output),&nread)==-EACCES);
    atto_fs_broker new_broker;
    assert(atto_fs_broker_init(&new_broker,root,&policy)!=0);
    puts("ATTO_HOST_FS_BROKER_HOST_ONLY_TEST_PASS");
    return 0;
}
