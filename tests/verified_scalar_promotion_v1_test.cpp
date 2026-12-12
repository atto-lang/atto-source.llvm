// Direct actual LLVM IR mutation tests, independent of the source parser.
#include "oreslang/backend/VerifiedScalarPromotionV1.hpp"
#include "llvm/AsmParser/Parser.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Support/SourceMgr.h"
#include "llvm/Support/raw_ostream.h"
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>
using namespace oreslang::verified_scalar_promotion_v1;
static void require(bool b){if(!b)std::abort();}
static std::string render(llvm::Module& m){std::string s;llvm::raw_string_ostream o(s);m.print(o,nullptr);o.flush();return s;}
static std::string ir(const std::string& body,const std::string& helperBody="ret i64 %x"){
 return R"(
declare void @llvm.lifetime.start.p0(i64 immarg, ptr nocapture)
declare void @llvm.lifetime.end.p0(i64 immarg, ptr nocapture)
declare void @foreign(ptr)
declare i64 @pure_foreign(i64) memory(none)
define internal i64 @"$atto_leading_scalar$0"(i64 %x) {
entry:
)"+helperBody+R"(
}
define i64 @__oreslang_guest_main(){
entry:
)"+body+"\n}\n";
}
int main(){
 const std::string valid=R"(
%a = alloca i64
call void @llvm.lifetime.start.p0(i64 8, ptr %a)
store i64 42, ptr %a
%v = load i64, ptr %a
%r = call i64 @"$atto_leading_scalar$0"(i64 %v)
call void @llvm.lifetime.end.p0(i64 8, ptr %a)
ret i64 %r
)";
 const std::string noMarkers=R"(
%a = alloca i64
store i64 42, ptr %a
%v = load i64, ptr %a
%r = call i64 @"$atto_leading_scalar$0"(i64 %v)
ret i64 %r
)";
 auto check=[](std::string text,bool admit){
  llvm::LLVMContext ctx;llvm::SMDiagnostic err;
  auto m=llvm::parseAssemblyString(text,err,ctx);
  if(!m){err.print("promotion-test",llvm::errs());std::abort();}
  require(!llvm::verifyModule(*m,&llvm::errs()));
  const auto before=render(*m);
  require(promote(*m)==admit);
  require(!llvm::verifyModule(*m,&llvm::errs()));
  const auto after=render(*m);
  if(!admit){require(before==after);return;}
  for(const auto& f:*m)if(!f.isDeclaration())for(const auto& b:f)for(const auto& i:b)
   require(!llvm::isa<llvm::AllocaInst>(i)&&!llvm::isa<llvm::LoadInst>(i)&&!llvm::isa<llvm::StoreInst>(i));
  require(before!=after);
 };
 auto replace=[](std::string s,const std::string& from,const std::string& to){
  const auto p=s.find(from);require(p!=std::string::npos&&s.find(from,p+from.size())==std::string::npos);
  s.replace(p,from.size(),to);return s;
 };
 check(ir(valid),true);
 check(ir(noMarkers,"%h=alloca i64\nstore i64 %x, ptr %h\n%y=load i64, ptr %h\nret i64 %y"),true);
 const std::vector<std::string> bad{
  ir(replace(noMarkers,"store i64 42, ptr %a\n","")), // no init
  ir(replace(noMarkers,"store i64 42, ptr %a","store i64 42, ptr %a\nstore i64 43, ptr %a")), // two defs
  ir(replace(noMarkers,"store i64 42, ptr %a","store volatile i64 42, ptr %a")),
  ir(replace(noMarkers,"%v = load i64, ptr %a","%v = load volatile i64, ptr %a")),
  ir(replace(noMarkers,"store i64 42, ptr %a","store i64 42, ptr %a\ncall void @foreign(ptr %a)")),
  ir(replace(valid,"i64 8, ptr %a)\nstore","i64 4, ptr %a)\nstore")),
  ir(replace(valid,"call void @llvm.lifetime.end.p0(i64 8, ptr %a)\n","")),
  ir(replace(valid,"%v = load i64, ptr %a","call void @llvm.lifetime.end.p0(i64 8, ptr %a)\n%v = load i64, ptr %a")),
  ir(replace(noMarkers,"%a = alloca i64","%a = alloca i64, i64 2")),
  ir(replace(noMarkers,"%r = call i64 @\"$atto_leading_scalar$0\"(i64 %v)","%r = call i64 @pure_foreign(i64 %v)")),
  ir(noMarkers,"%h=alloca i64\n%y=load i64, ptr %h\nret i64 %y"), // main good, helper bad: no partial mutation
  ir(R"(
%a = alloca i64
%cond = icmp eq i64 1, 1
br i1 %cond, label %yes, label %merge
yes:
store i64 42, ptr %a
br label %merge
merge:
%v=load i64, ptr %a
ret i64 %v
)"), // store does not dominate load
 };
 for(const auto& x:bad)check(x,false);
 std::cout<<"LLVM_SCALAR_PROMOTION_MUTATIONS_PASS positives=2 denials="<<bad.size()<<" unchanged_on_denial="<<bad.size()<<"\n";
}
