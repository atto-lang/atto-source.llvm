#include "oreslang/frontend/QuantityUnit.hpp"
#include <fstream>
#include <iostream>
#include <sstream>
#include <set>
#include <vector>
#include <stdexcept>
using oreslang::QuantityUnit;
static void require(bool ok,const std::string& message){if(!ok)throw std::runtime_error(message);}
static QuantityUnit scale(const std::string& steps){
  auto s=QuantityUnit::base("Time");
  if(steps!="1"){
    std::istringstream stream(steps);std::string step;
    while(std::getline(stream,step,','))s=s.scale(std::stoll(step.substr(1)),step[0]=='/');
  }
  return s;
}
int main(int argc,char**argv){
  require(argc==2,"fixture argument");std::ifstream input(argv[1]);require(bool(input),"fixture open");
  std::set<std::string> ids;std::string line;
  while(std::getline(input,line)){
    if(line.empty()||line[0]=='#')continue;
    std::vector<std::string> r;std::istringstream row(line);std::string field;
    while(std::getline(row,field,'\t'))r.push_back(field);
    require(r.size()==6&&ids.insert(r[0]).second,"bad row");
    std::string kind,value="-";
    try{value=std::to_string(scale(r[2]).convert_exact(std::stoll(r[1]),scale(r[3])));kind="value";}
    catch(const std::runtime_error& e){
      std::string m=e.what();
      if(m.rfind("E_UNIT_LIMIT:",0)==0)kind="limit";
      else if(m.rfind("E_UNIT_RANGE:",0)==0)kind="range";
      else if(m.rfind("E_UNIT_INEXACT:",0)==0)kind="inexact";
      else throw;
    }
    require(kind==r[4]&&value==r[5],r[0]+": "+kind+" "+value);
  }
  require(ids.size()==28,"incomplete corpus");
  const auto t=QuantityUnit::base("Time");
  require(t.combine(t,true).scalar(),"dimension cancellation");
  bool rejected=false;
  try{(void)t.convert_exact(1,QuantityUnit::base("Length"));}
  catch(const std::runtime_error& e){rejected=std::string(e.what()).rfind("E_UNIT_DIMENSION:",0)==0;}
  require(rejected,"dimension mismatch admitted");
  auto power=t;for(int i=1;i<64;++i)power=power.combine(t,false);
  rejected=false;try{(void)power.combine(t,false);}catch(const std::runtime_error&e){rejected=std::string(e.what()).rfind("E_UNIT_LIMIT:",0)==0;}
  require(rejected,"exponent limit admitted");
  std::cout<<"LLVM_EXACT_QUANTITY_COMPONENT_PASS 28 shared cases plus structural checks\n";
}
