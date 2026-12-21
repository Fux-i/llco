#pragma once

#include <llco/core/task.hpp>

#include <semaphore>

namespace llco {

// blocks the calling thread until the task finishes, then returns its value
template <typename T, FrameAllocator Alloc>
auto sync_wait(task<T, Alloc> &&t) -> T {
    std::binary_semaphore done{0};
    t.handle().promise().set_completion(done);
    t.resume(); // start it here, let it continue on whichever engine it needs to
    done.acquire();
    return t.handle().promise().result();
}

} // namespace llco
