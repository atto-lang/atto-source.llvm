#pragma once

#include "oreslang/frontend/Parser.hpp"

#include <string>
#include <vector>

namespace oreslang {

// Enforces explicit ownership operations in the LLVM i64-only source subset.
// Admits only call-scoped i64 borrows/reborrows. General references, pointer
// projections, actor hops and suspension still fail closed before codegen.
void validate_i64_ownership(Program& program);

// Borrow-report lane only (atto-borrow-backend-report-v1). Records which
// top-level functions the checker started, in order, so a rejection can be
// attributed to the function being checked. Observation never changes a
// verdict. The observer is thread-local; pass nullptr to detach.
struct OwnershipCheckOrder {
    bool entered = false;        // validate_i64_ownership was reached
    bool functions_done = false; // every top-level function was checked
    std::vector<std::string> functions;
};
void set_ownership_check_order_observer(OwnershipCheckOrder* observer);

} // namespace oreslang
