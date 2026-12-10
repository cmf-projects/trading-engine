#pragma once

#include <cstddef>
#include <functional>

namespace te {

// A session-scoped team. Nested ForEach calls submit work to the same team.
// Both calls join their tasks before returning or propagating an exception.
class WorkerTeam {
public:
    static void Run(int workers, const std::function<void(const WorkerTeam&)>& body);
    void ForEach(std::size_t count, const std::function<void(std::size_t)>& body) const;
    [[nodiscard]] std::size_t Size() const { return size_; }

    WorkerTeam(const WorkerTeam&) = delete;
    WorkerTeam& operator=(const WorkerTeam&) = delete;

private:
    explicit WorkerTeam(std::size_t size) : size_(size) {}
    std::size_t size_;
};

}  // namespace te
