#pragma once
// Trusted synchronous host/LLVM bridge. No guest raw-pointer admission,
// no aggregate atomics, no promise that arbitrary caller-supplied IR is safe.
// The lease and owner must not be concurrently moved/released/closed by callers.
#include "oreslang/types/InvertedPhysicalOwnerV1.hpp"
#include <cstdint>
#include <stdexcept>

namespace oreslang::dop::mir {
namespace owner_scalar_llvm_detail {
extern "C" std::uint64_t atto_owner_load_i64_v1(const std::byte*);
extern "C" std::uint64_t atto_owner_load_bool_v1(const std::byte*);
extern "C" std::uint64_t atto_owner_load_f64_v1(const std::byte*);
extern "C" void atto_owner_store_i64_v1(std::byte*,std::uint64_t);
extern "C" void atto_owner_store_bool_v1(std::byte*,std::uint64_t);
extern "C" void atto_owner_store_f64_v1(std::byte*,std::uint64_t);
}
inline std::uint64_t load_owner_scalar_llvm_v1(const InvertedPhysicalOwnerV1::AccessLease& lease) {
    using namespace owner_scalar_llvm_detail;
    const auto kind=lease.scalar_kind();
    const auto width=lease.width();
    const auto* cell=lease.read_cell();
    switch(kind) {
    case InvertedScalarKind::I64:
        if(width==8)return atto_owner_load_i64_v1(cell);
        break;
    case InvertedScalarKind::F64:
        if(width==8)return atto_owner_load_f64_v1(cell);
        break;
    case InvertedScalarKind::Bool:
        if(width==1) {
            const auto value=atto_owner_load_bool_v1(cell);
            if(value>1)throw std::logic_error("noncanonical bool in owner");
            return value;
        }
        break;
    }
    throw std::logic_error("invalid scalar kind or width");
}
inline void store_owner_scalar_llvm_v1(const InvertedPhysicalOwnerV1::AccessLease& lease,std::uint64_t bits) {
    using namespace owner_scalar_llvm_detail;
    const auto kind=lease.scalar_kind();
    const auto width=lease.width();
    auto* cell=lease.write_cell();
    switch(kind) {
    case InvertedScalarKind::I64:
        if(width==8){atto_owner_store_i64_v1(cell,bits);return;}
        break;
    case InvertedScalarKind::F64:
        if(width==8){atto_owner_store_f64_v1(cell,bits);return;}
        break;
    case InvertedScalarKind::Bool:
        if(width==1&&bits<=1){atto_owner_store_bool_v1(cell,bits);return;}
        break;
    }
    throw std::invalid_argument("invalid scalar width or noncanonical bool store");
}
}
