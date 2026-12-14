#include "ContinuationCheckpointGraphV1.hpp"
#include <cstdint>
#include <iostream>
#include <stdexcept>
using oreslang::checkpoint_graph_v1::allCyclesCrossCheckpoint;
int main(){
 std::uint32_t rng=0x8f1267u;auto next=[&](){rng^=rng<<13;rng^=rng>>17;rng^=rng<<5;return rng;};
 unsigned accepted=0,rejected=0;
 for(unsigned t=0;t<24000;++t){
  const unsigned n=1+next()%32;
  std::vector<std::vector<std::size_t>> e(n);std::vector<bool> cut(n);
  for(unsigned i=0;i<n;++i){cut[i]=next()%4!=0;for(unsigned j=0;j<n;++j)if(next()%9==0)e[i].push_back(j);}
  std::vector<std::vector<bool>> reach(n,std::vector<bool>(n));
  for(unsigned i=0;i<n;++i)if(!cut[i])for(auto j:e[i])reach[i][j]=true;
  for(unsigned k=0;k<n;++k)for(unsigned i=0;i<n;++i)for(unsigned j=0;j<n;++j)reach[i][j]=reach[i][j]||(reach[i][k]&&reach[k][j]);
  bool want=true;for(unsigned i=0;i<n;++i)want=want&&!reach[i][i];
  if(allCyclesCrossCheckpoint(e,cut)!=want)throw std::runtime_error("checkpoint graph differential mismatch");
  if(want)++accepted;else ++rejected;
 }
 if(!accepted||!rejected)throw std::runtime_error("coverage missing");
 if(allCyclesCrossCheckpoint({{9}},{true}))throw std::runtime_error("bad successor accepted even at checkpoint");
 std::cout<<"CFG_GRAPH_PASS accepted="<<accepted<<" rejected="<<rejected<<" invalid_control=1\n";
}
