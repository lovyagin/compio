#ifndef COMPIO_STRESS_FAULTS_HPP_
#define COMPIO_STRESS_FAULTS_HPP_

namespace faults {

enum kind : unsigned {
    write = 1,
    read = 2,
    flush = 4,
    seek = 8,
    sync = 16,
    truncate = 32,
    memory = 64,
    any_io = write | read | flush | seek | sync | truncate,
};

// After `countdown` calls of the given kinds one of them fails, or with `sticky` every later one.
void arm(unsigned kinds, long countdown, bool sticky, int error);
void disarm();
void rearm(); // goes on where disarm() stopped
bool fired();

// Memory of the test itself never runs out: a thread that calls test_thread() sees failures
// only inside library_call. The library's own threads always see them.
void test_thread();

class library_call {
public:
    library_call();
    ~library_call();
    library_call(const library_call &) = delete;
    library_call &operator=(const library_call &) = delete;
};

} // namespace faults

#endif // COMPIO_STRESS_FAULTS_HPP_
