#include "migration_budget.hpp"
#include <cassert>
#include <iostream>

int main() {
    uint64_t checks = 0;
    for (uint64_t g = 1; g <= 10000; ++g) {
        MigrationBudget b;
        assert(b.reset(g)); ++checks;
        assert(!b.consume(g-1)); ++checks;
        for (unsigned i=0; i<MigrationBudget::limit; ++i) {
            assert(b.permits(g) && b.consume(g) && b.used()==i+1); ++checks;
            assert(!b.reset(g)); ++checks;
        }
        assert(!b.permits(g) && !b.consume(g) && b.used()==2); ++checks;
        assert(b.reset(g+1) && b.used()==0 && !b.consume(g)); ++checks;
    }
    MigrationBudget end;
    assert(end.reset(UINT64_MAX) && !end.reset(0) && !end.reset(UINT64_MAX)); ++checks;
    std::cout << "MIGRATION_BUDGET_PASS checks=" << checks << '\n';
}
