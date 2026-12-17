#include "oreslang/backend/CbcScalarTranslationV1.hpp"
#include <iostream>
using namespace oreslang::cbc_v1;
int main(){
 const Program identity{{},0};
 const Program addZero{{{Op::constant,0,0},{Op::add,0,1}},2};
 const Program addSubOne{{{Op::constant,1,0},{Op::add,0,1},{Op::sub,2,1}},3};
 const Program effect{{{Op::effect,0,0}},0};
 const Program malformed{{{Op::add,0,9}},1};
 const Program badOp{{{static_cast<Op>(999),0,0}},0};
 const Program effectBeforeOverflow{{{Op::effect,0,0},{Op::constant,1,0},{Op::add,0,1}},2};
 const Program effectAfterOverflow{{{Op::constant,1,0},{Op::add,0,1},{Op::effect,0,0}},2};
 const Program tooLong{std::vector<Inst>(257,Inst{Op::effect,0,0}),0};
 const Program hiddenOperand{{{Op::constant,0,1}},0};
 if(!validates(addZero,identity)||!validates(effect,effect)||validates(addSubOne,identity)||validates(effect,identity)||validates(malformed,identity)||validates(badOp,identity)||validates(effectBeforeOverflow,effectAfterOverflow)||validates(tooLong,identity)||validates(hiddenOperand,identity))return 1;
 auto boundary=run(addSubOne,127);if(!boundary||!boundary->overflow)return 2;
 // Independent signed integer oracle for both ops across all i8 pairs.
 for(int y=-128;y<=127;++y)for(int x=-128;x<=127;++x)for(Op op:{Op::add,Op::sub}){
   const Program p{{{Op::constant,y,0},{op,0,1}},2};
   const int expected=op==Op::add?x+y:x-y;
   const auto actual=run(p,x);
   const bool overflow=expected < -128 || expected > 127;
   if(!actual||actual->overflow!=overflow||(!overflow&&actual->value!=expected)||!actual->effects.empty())return 3;
 }
 std::cout<<"CBC_SCALAR_TRANSLATION_HOST_PASS 2 positive / 7 negative transformations; 131072 arithmetic oracle checks\n";
}
