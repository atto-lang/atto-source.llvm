// Linux x86-64 LLVM 19 reference emitter for catalog.ll.
#include <stdio.h>
typedef void *Ref;
extern void LLVMInitializeX86TargetInfo(void),LLVMInitializeX86Target(void),
 LLVMInitializeX86TargetMC(void),LLVMInitializeX86AsmPrinter(void);
extern Ref LLVMContextCreate(void);
extern int LLVMCreateMemoryBufferWithContentsOfFile(const char*,Ref*,char**);
extern int LLVMParseIRInContext(Ref,Ref,Ref*,char**),LLVMVerifyModule(Ref,int,char**);
extern int LLVMGetTargetFromTriple(const char*,Ref*,char**);
extern Ref LLVMCreateTargetMachine(Ref,const char*,const char*,const char*,int,int,int);
extern int LLVMTargetMachineEmitToFile(Ref,Ref,char*,int,char**);
int main(int argc,char** argv){
 if(argc!=3)return 2;
 LLVMInitializeX86TargetInfo();LLVMInitializeX86Target();LLVMInitializeX86TargetMC();LLVMInitializeX86AsmPrinter();
 Ref buf,mod,target;char *err=NULL;
 const char* triple="x86_64-pc-linux-gnu";
 if(LLVMCreateMemoryBufferWithContentsOfFile(argv[1],&buf,&err)||
 LLVMParseIRInContext(LLVMContextCreate(),buf,&mod,&err)||LLVMVerifyModule(mod,2,&err)||
 LLVMGetTargetFromTriple(triple,&target,&err))goto fail;
 Ref machine=LLVMCreateTargetMachine(target,triple,"generic","",2,2,0);
 if(machine && !LLVMTargetMachineEmitToFile(machine,mod,argv[2],1,&err))return 0;
 fail:fprintf(stderr,"%s\n",err?err:"LLVM failure");return 1;
}
