// Unscored i40e diagnostic. Use the original object files and wait for the
// driver's counters to update after the data interval, before device teardown.
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <sys/wait.h>
#include <unistd.h>

static void snapshot() {
    const char* device = std::getenv("TICKRING_OBSERVE_DEVICE");
    if (!device) std::abort();
    sleep(3);
    std::cout << "\n[nic-before-detach]\n" << std::flush;
    const pid_t child = fork();
    if (child == 0) {
        execlp("ethtool", "ethtool", "-S", device, static_cast<char*>(nullptr));
        _exit(1);
    }
    int status;
    if (child < 0 || waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status))
        std::abort();
    std::cout << "[nic-end]\n" << std::flush;
}

#ifdef TX
struct xsk_socket;
extern "C" void __real_xsk_socket__delete(xsk_socket*);
extern "C" void __wrap_xsk_socket__delete(xsk_socket* socket) {
    snapshot();
    __real_xsk_socket__delete(socket);
}
#else
extern "C" int __real_bpf_link_detach(int);
extern "C" int __wrap_bpf_link_detach(int fd) {
    snapshot();
    return __real_bpf_link_detach(fd);
}
#endif
