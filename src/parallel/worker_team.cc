#include "parallel/worker_team.hpp"

#include <omp.h>

#include <exception>
#include <mutex>

namespace te {

void WorkerTeam::Run(int workers, const std::function<void(const WorkerTeam&)>& body) {
    if (workers <= 1) {
        body(WorkerTeam(1));
        return;
    }
    std::exception_ptr error;
    #pragma omp parallel num_threads(workers)
    {
        // The calling thread drives the venue. The rest of the team can run
        // its tasks while waiting at the parallel region's final barrier.
        if (omp_get_thread_num() == 0) {
            try {
                body(WorkerTeam(omp_get_num_threads()));
            } catch (...) {
                error = std::current_exception();
            }
        }
    }
    if (error) std::rethrow_exception(error);
}

void WorkerTeam::ForEach(std::size_t count, const std::function<void(std::size_t)>& body) const {
    if (size_ == 1 || count < 2) {
        for (std::size_t i = 0; i < count; ++i) body(i);
        return;
    }
    std::exception_ptr error;
    std::size_t first_error = count;
    std::mutex error_mutex;
    #pragma omp taskgroup
    {
        for (std::size_t i = 0; i < count; ++i) {
            #pragma omp task firstprivate(i) shared(body, error, first_error, error_mutex)
            {
                try {
                    body(i);
                } catch (...) {
                    const std::lock_guard lock(error_mutex);
                    if (i < first_error) {
                        first_error = i;
                        error = std::current_exception();
                    }
                }
            }
        }
    }
    if (error) std::rethrow_exception(error);
}

}  // namespace te
