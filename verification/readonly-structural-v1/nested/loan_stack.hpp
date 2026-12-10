#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
namespace atto::loan_reference {
// Two authoritative owner identities; handles 0 and 2 alias owner 0.
// This is a conservative whole-owner reference, not compiler/runtime authority.
class Loans {
    struct Frame { std::array<unsigned,2> shared{}; std::array<bool,2> exclusive{}; };
    std::array<Frame,2> frames_{};
    std::array<bool,2> moved_{};
    unsigned depth_=0;
public:
    Loans()=default;
    Loans(const Loans&)=delete; Loans& operator=(const Loans&)=delete;
    bool enter() noexcept { if(depth_==frames_.size())return false; frames_[depth_++]={}; return true; }
    bool leave() noexcept { if(!depth_)return false;frames_[--depth_]={};return true; }
    bool use(unsigned handle,char op) noexcept {
        if(!depth_||handle>2)return false;
        const unsigned owner=handle==1?1:0;
        unsigned shared=0; bool exclusive=false;
        for(unsigned i=0;i<depth_;++i){shared+=frames_[i].shared[owner];exclusive|=frames_[i].exclusive[owner];}
        if(moved_[owner]||exclusive)return false;
        auto& f=frames_[depth_-1];
        switch(op){
            case 'P': if(f.shared[owner]>=2)return false; ++f.shared[owner];return true;
            case 'R': return true;
            case 'M': if(shared)return false;f.exclusive[owner]=true;return true;
            case 'T': if(shared)return false;moved_[owner]=true;return true;
            default:return false;
        }
    }
    // Stable encoding for bounded model comparison, includes frame-local counts.
    unsigned snapshot() const noexcept {
        unsigned n=depth_;n=n*2+moved_[0];n=n*2+moved_[1];
        for(auto& f:frames_)for(unsigned o=0;o<2;++o){n=n*3+f.shared[o];n=n*2+f.exclusive[o];}
        return n;
    }
    // Reference stack guard: lexical lifetimes required, no manual leave while live.
    class Scope {
        Loans* p_;
    public:
        explicit Scope(Loans& p) noexcept:p_(p.enter()?&p:nullptr){}
        Scope(const Scope&)=delete;Scope& operator=(const Scope&)=delete;
        ~Scope(){if(p_)p_->leave();}
        explicit operator bool()const noexcept{return p_!=nullptr;}
    };
};
}
