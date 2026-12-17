#pragma once
#include <algorithm>
#include <cstddef>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace atto::io {
// Serialized byte framing only. The descriptor broker owns unread chunk tails,
// physical tickets, and transport. NativeStdinLease validates record UTF-8.
class NativeStdinFramer final {
public:
    enum class Status { NeedInput, Record, Eof, Quota, Busy };
    struct Step { Status status; std::size_t consumed; };
private:
    static std::size_t checked(std::size_t n) {
        if(n==0||n>65536)throw std::invalid_argument("stdin record quota");
        return n;
    }
    std::vector<char> bytes_;
    std::size_t used_=0, record_=0;
    bool ready_=false, ended_=false, failed_=false;
    void clear() noexcept {
        std::fill_n(bytes_.begin(),used_,char{0});used_=record_=0;ready_=false;
    }
    Status quota() noexcept {clear();failed_=true;return Status::Quota;}
public:
    explicit NativeStdinFramer(std::size_t limit=65536):bytes_(checked(limit)+1){}
    NativeStdinFramer(const NativeStdinFramer&)=delete;
    NativeStdinFramer& operator=(const NativeStdinFramer&)=delete;
    NativeStdinFramer(NativeStdinFramer&&)=delete;
    NativeStdinFramer& operator=(NativeStdinFramer&&)=delete;
    // Stops at the first completed record. Never retains a caller's chunk.
    // A nonempty tail must be replayed after the record has been committed.
    Step feed(std::string_view input) noexcept {
        if(failed_)return {Status::Quota,0};
        if(ready_)return {Status::Busy,0};
        if(ended_)return {Status::Eof,0};
        const auto limit=bytes_.size()-1;
        for(std::size_t i=0;i<input.size();++i) {
            const char b=input[i];
            if(b=='\n') {
                record_=used_-(used_&&bytes_[used_-1]=='\r'?1:0);
                ready_=true;return {Status::Record,i+1};
            }
            if(used_==bytes_.size()||(used_==limit&&b!='\r'))
                return {quota(),i+1};
            bytes_[used_++]=b;
        }
        return {Status::NeedInput,input.size()};
    }
    Status finish() noexcept {
        if(failed_)return Status::Quota;
        if(ready_)return Status::Busy;
        if(ended_)return Status::Eof;
        ended_=true;
        if(used_==0)return Status::Eof;
        if(used_==bytes_.size())return quota();
        record_=used_;ready_=true;return Status::Record;
    }
    // A view is valid only until acknowledge or destruction; an empty record
    // is distinguished from no record by has_record().
    bool has_record() const noexcept {return ready_;}
    std::string_view record() const noexcept {
        return ready_?std::string_view(bytes_.data(),record_):std::string_view{};
    }
    bool acknowledge() noexcept {
        if(!ready_)return false;
        clear();return true;
    }
};
}
