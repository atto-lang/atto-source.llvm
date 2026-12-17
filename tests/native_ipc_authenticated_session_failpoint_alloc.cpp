#include <atomic>
#include <cstdlib>
#include <new>

static std::atomic<int> fails_after{-1};

void* operator new(std::size_t size) {
    const int previous = fails_after.load();
    if (previous >= 0 && fails_after.fetch_sub(1) == 0)
        throw std::bad_alloc();
    if (void* memory = std::malloc(size == 0 ? 1 : size))
        return memory;
    throw std::bad_alloc();
}

void operator delete(void* memory) noexcept {
    std::free(memory);
}

void operator delete(void* memory, std::size_t) noexcept {
    std::free(memory);
}

void set_native_ipc_fail_after(int remaining) noexcept {
    fails_after.store(remaining);
}
