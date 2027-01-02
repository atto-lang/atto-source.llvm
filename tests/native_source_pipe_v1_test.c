#include "oreslang/runtime/NativeSourcePipeV1.h"
#include "oreslang/runtime/NativeStringRegionInternal.h"
#include "oreslang/runtime/NativeStringRegion.h"
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#define require(value) do { if (!(value)) abort(); } while (0)
static const OresSourceValueNodeV2 ints[] = {{ORES_SOURCE_VALUE_INT,0,0,0,0,0}};
static const OresSourceValueNodeV2 strings[] = {{ORES_SOURCE_VALUE_STRING,0,0,0,0,0}};
static const OresSourceValueLayoutV2 integer = {ints,1,NULL,0,0};
static const OresSourceValueLayoutV2 text = {strings,1,NULL,0,0};
static const OresSourceActorProtocolV2 service_protocol[] = {{{ints,1,NULL,0,0},{ints,1,NULL,0,0}}};
static atomic_int retired, service_calls;
struct StageState { int64_t service, payload, length, future; };
static struct StageState *stage_storage(OresSourceGenericActorContextV1 *context) {
    struct StageState *state=NULL;
    require(ores_source_cli_actor_storage_v2(context,sizeof(*state),8,(void **)&state)==ORES_SOURCE_OP_OK);
    return state;
}
static int32_t prepare(OresSourceGenericActorContextV1 *context,OresSourceValueAccessV2 *out) {
    require(stage_storage(context)); *out=(OresSourceValueAccessV2){0}; return 1;
}
static int32_t scratch(OresSourceGenericActorContextV1 *context) { return context?1:0; }
static int64_t retire(OresSourceGenericActorContextV1 *context,int32_t initialized) {
    require(context && initialized); atomic_fetch_add(&retired,1); return ORES_SOURCE_ROOT_COMPLETED;
}
static int64_t service_receive(OresSourceGenericActorContextV1 *context,int64_t mail,uint64_t protocol,int64_t value,int64_t*out) {
    require(context && mail && !protocol && out); atomic_fetch_add(&service_calls,1); *out=value+1; return ORES_SOURCE_ROOT_COMPLETED;
}
uint64_t oreslang_source_actor_count_v2(void) { return 1; }
int32_t oreslang_source_actor_descriptor_v2(uint64_t index,uint64_t size,OresSourceGenericActorDescriptorV2*out) {
    if(index||size!=sizeof(*out)||!out)return 0;
    *out=(OresSourceGenericActorDescriptorV2){2,sizeof(*out),"SizeService",11,service_protocol,1,NULL,0,1,1,{0,0},prepare,NULL,service_receive,retire,scratch,scratch}; return 1;
}
static int64_t emit(int64_t mail,int64_t value,int64_t pc) {
    const int status=ores_source_cli_pipe_emit(mail,value,pc);
    if(status==ORES_SOURCE_AWAIT_PARKED)return ORES_SOURCE_ROOT_SUSPENDED;
    require(status==ORES_SOURCE_AWAIT_READY);
    return ores_source_cli_pipe_emit_result()==ORES_SOURCE_OP_OK?ORES_SOURCE_ROOT_COMPLETED:ORES_SOURCE_ROOT_FAILED;
}
static int64_t pass(OresSourceGenericActorContextV1 *context,int64_t mail,int64_t value) { require(context);return emit(mail,value,2); }
static int64_t resume_pass(OresSourceGenericActorContextV1*context,int64_t mail,int64_t pc) {require(context&&mail&&pc==2);return ores_source_cli_pipe_emit_result()==ORES_SOURCE_OP_OK?ORES_SOURCE_ROOT_COMPLETED:ORES_SOURCE_ROOT_FAILED;}
static int64_t init_enricher(OresSourceGenericActorContextV1 *context,const int64_t*args,uint64_t count) {require(count==1&&args[0]);stage_storage(context)->service=args[0];return ORES_SOURCE_ROOT_COMPLETED;}
static int64_t enrich_reply(OresSourceGenericActorContextV1 *context,int64_t mail) {
    struct StageState *state=stage_storage(context); OresSourceRequestReceiptV1 receipt={0};
    require(ores_source_cli_actor_request_result_v2(NULL,&receipt)==ORES_SOURCE_OP_OK&&receipt.kind==ORES_SOURCE_REQUEST_OK&&receipt.value==state->length+1);
    const char *bytes=NULL;size_t length=0;
    require(ores_string_region_view(state->payload,&bytes,&length)&&length==(size_t)state->length);
    char *line=malloc(length+1);require(line);memcpy(line,bytes,length);line[length]='\n';
    const int64_t value=ores_string_region_owned_copy(line,length+1);free(line);require(value);
    return emit(mail,value,2);
}
static int64_t enrich(OresSourceGenericActorContextV1*context,int64_t mail,int64_t value) {
    struct StageState *state=stage_storage(context);const char*bytes=NULL;size_t length=0;
    require(ores_string_region_view(value,&bytes,&length));state->payload=value;state->length=(int64_t)length;
    require(ores_source_cli_actor_request_v2(state->service,0,state->length,NULL,&state->future)==ORES_SOURCE_OP_OK);
    const int status=ores_source_cli_actor_await_request(state->future,1);
    if(status==ORES_SOURCE_AWAIT_PARKED)return ORES_SOURCE_ROOT_SUSPENDED;
    require(status==ORES_SOURCE_AWAIT_READY);return enrich_reply(context,mail);
}
static int64_t resume_enrich(OresSourceGenericActorContextV1*context,int64_t mail,int64_t pc) {
    return pc==1?enrich_reply(context,mail):resume_pass(context,mail,pc);
}
static void cancelled(OresSourceGenericActorContextV1*context,int64_t mail){require(context&&mail);}
uint64_t oreslang_source_pipe_actor_count_v1(void){return 2;}
int32_t oreslang_source_pipe_actor_descriptor_v1(uint64_t index,uint64_t size,OresSourcePipeActorDescriptorV1*out){
    if(index>1||size!=sizeof(*out)||!out)return 0;
    *out=(OresSourcePipeActorDescriptorV1){1,sizeof(*out),index?"Enrich":"Pass",index?6u:4u,text,text,index?&integer:NULL,index,index,
        prepare,index?init_enricher:NULL,index?enrich:pass,index?resume_enrich:resume_pass,cancelled,retire,scratch,scratch};return 1;
}
static atomic_int task_retired;
static int32_t pipe_task_prepare(OresSourceTaskContextV1 *task, OresSourceValueAccessV2 *out) {
    require(task); *out=(OresSourceValueAccessV2){0}; return 1;
}
static int64_t pipe_task_init(OresSourceTaskContextV1 *task, int64_t *out) {
    (void)out;
    int64_t service=0,ready=0,stages[2]={0},stream=0,graph=0;
    OresSourceErrorV1 error={0};
    require(ores_source_cli_task_capture(task,0,&service)==1);
    require(ores_source_cli_task_capture(task,1,&ready)==1);
    require(ores_source_cli_pipe_spawn(0,NULL,0,NULL,1,&stages[0])==1);
    require(ores_source_cli_pipe_spawn(1,&service,1,NULL,1,&stages[1])==1);
    require(ores_source_cli_stdin(&stream)==1);
    const uint64_t capacities[]={1,1,1};
    require(ores_source_cli_pipe_open(stream,stages,2,capacities,3,&graph,&error)==1);
    require(ores_source_cli_channel_write_v2(ready,42,NULL,1)==ORES_SOURCE_AWAIT_READY);
    require(ores_source_cli_channel_write_result_v2()==1);
    require(ores_source_cli_pipe_await_done(graph,2)==ORES_SOURCE_AWAIT_PARKED);
    return ORES_SOURCE_ROOT_SUSPENDED;
}
static int64_t pipe_task_resume(OresSourceTaskContextV1 *task,int64_t pc,int64_t*out) {
    (void)task;(void)pc;(void)out;abort();
}
static void pipe_task_retire(OresSourceTaskContextV1 *task) { require(task);atomic_fetch_add(&task_retired,1); }
struct RootState{int64_t service,stages[2],graph,scope,ready,task;int step,cancel_mode;};
static struct RootState*storage(OresSourceRootContextV1*root){struct RootState*state=NULL;require(ores_source_root_storage(root,sizeof(*state),8,(void**)&state)==1);return state;}
static int64_t next(OresSourceRootContextV1*root);
static int64_t consumed(OresSourceRootContextV1*root){
    struct RootState*state=storage(root);OresSourceErrorV1 error={0};
    if(state->step==0){
        require(ores_source_cli_actor_spawn_result_v2(&state->service,&error)==1);
        if(state->cancel_mode){
            require(ores_source_cli_channel_new_v2(1,&integer,&state->ready)==1);
            require(ores_source_cli_task_scope_begin(&state->scope)==1);
            const int64_t captures[]={state->service,state->ready};
            require(ores_source_cli_task_spawn_v2(pipe_task_prepare,pipe_task_init,pipe_task_resume,pipe_task_retire,captures,2,1,0,2,&integer,&state->task)==1);
            ++state->step;return next(root);
        }
        require(ores_source_cli_pipe_spawn(0,NULL,0,NULL,1,&state->stages[0])==1);
        require(ores_source_cli_pipe_spawn(1,&state->service,1,NULL,1,&state->stages[1])==1);
        int64_t stream=0;require(ores_source_cli_stdin(&stream)==1);const uint64_t capacities[]={1,1,1};
        require(ores_source_cli_pipe_open(stream,state->stages,2,capacities,3,&state->graph,&error)==1);
    } else if(state->cancel_mode){
        if(state->step==1){int64_t ready=0;require(ores_source_cli_channel_read_result_v2(NULL,&ready)==1&&ready==42);}
        else if(state->step==2){
            if(state->cancel_mode==2) require(ores_source_cli_write_result(&error)==1);
            else {require(ores_source_cli_task_scope_result()==1&&atomic_load(&task_retired)==1);require(ores_source_cli_actor_stop(state->service)==1);}
        }
        else require(ores_source_cli_actor_done_result()==1);
    } else if(state->step==1){
        require(ores_source_cli_pipe_done_result(&error)==1);
        for(size_t i=0;i<2;i++)require(ores_source_cli_actor_stop(state->stages[i])==1);
        require(ores_source_cli_actor_stop(state->service)==1);
    } else require(ores_source_cli_actor_done_result()==1);
    ++state->step;return next(root);
}
static int64_t next(OresSourceRootContextV1*root){
    struct RootState*state=storage(root);int status;
    if(state->step==0)status=ores_source_cli_actor_await_spawn_v2(state->service,1);
    else if(state->cancel_mode){
        if(state->step==1)status=ores_source_cli_channel_read_v2(state->ready,2);
        else if(state->step==2)status=state->cancel_mode==2?ores_source_cli_write(1,ores_string_literal("ready",5),1,3):ores_source_cli_task_scope_finish(state->scope,3);
        else if(state->step==3)status=state->cancel_mode==2?ores_source_cli_task_await(state->task,4):ores_source_cli_actor_await_done(state->service,4);
        else{require(atomic_load(&task_retired)==1&&atomic_load(&service_calls)==0);return ORES_SOURCE_ROOT_COMPLETED;}
    }
    else if(state->step==1)status=ores_source_cli_pipe_await_done(state->graph,2);
    else if(state->step<5)status=ores_source_cli_actor_await_done(state->step<4?state->stages[state->step-2]:state->service,state->step+1);
    else {require(atomic_load(&service_calls)==200&&atomic_load(&retired)==3);return ORES_SOURCE_ROOT_COMPLETED;}
    if(status==ORES_SOURCE_AWAIT_PARKED)return ORES_SOURCE_ROOT_SUSPENDED;
    require(status==ORES_SOURCE_AWAIT_READY);return consumed(root);
}
int64_t oreslang_source_main_init(OresSourceRootContextV1*root){struct RootState*state=storage(root);int64_t args=0;require(ores_source_cli_args_count(&args)==1);state->cancel_mode=args!=0;if(args){int64_t arg=0;const char*bytes=NULL;size_t length=0;require(ores_source_cli_arg(0,&arg)==1&&ores_string_region_view(arg,&bytes,&length));if(length==6&&!memcmp(bytes,"signal",6))state->cancel_mode=2;}require(ores_source_cli_actor_spawn_v2(0,NULL,0,NULL,&state->service)==1);return next(root);}
int64_t oreslang_source_main_resume(OresSourceRootContextV1*root,int64_t pc){require(pc==storage(root)->step+1);return consumed(root);}
void oreslang_source_main_retire(OresSourceRootContextV1*root){require(storage(root)->cancel_mode==2?storage(root)->step==3:storage(root)->step==(storage(root)->cancel_mode?4:5));}
