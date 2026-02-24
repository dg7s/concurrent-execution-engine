#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <string>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

#ifdef __cplusplus
#define _Noreturn [[noreturn]]
extern "C" {
#endif

#include "common/err.h"

#ifdef __cplusplus
}
#endif

#ifndef STATE_SIZE
#define STATE_SIZE 4
#endif
#ifndef ACTION_SIZE
#define ACTION_SIZE 4
#endif
#ifndef NAME_SIZE
#define NAME_SIZE 4
#endif

volatile sig_atomic_t shutdown_flag = 0;

struct Config {
    const char* policy_path;
    const char* env_path;
    int max_concurrent_policy_calls;
    int max_concurrent_calls;
    int max_active_environments;
    std::vector<char*> extra_args;
};

void set_cloexec(int fd)
{
    int flags = fcntl(fd, F_GETFD);
    if (flags == -1)
        syserr("fcntl F_GETFD");
    if (fcntl(fd, F_SETFD, flags | FD_CLOEXEC) == -1)
        syserr("fcntl F_SETFD");
}

void write_all(int fd, const void* buf, size_t count)
{
    const char* ptr = (const char*)buf;
    size_t left = count;
    while (left > 0) {
        ssize_t written = write(fd, ptr, left);
        if (written < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EPIPE)
                return;
            syserr("write");
        }
        left -= written;
        ptr += written;
    }
}

void read_all(int fd, void* buf, size_t count)
{
    char* ptr = (char*)buf;
    size_t left = count;
    while (left > 0) {
        ssize_t n = read(fd, ptr, left);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            syserr("read");
        }
        if (n == 0)
            fatal("Unexpected EOF");
        left -= n;
        ptr += n;
    }
}

void sem_init(int fd[2], int count)
{
    if (pipe(fd) == -1)
        syserr("pipe");
    if (count > 0) {
        std::vector<char> tokens(count, '.');
        write_all(fd[1], tokens.data(), count);
    }
}

void sem_wait(int fd)
{
    char buf;
    read_all(fd, &buf, 1);
}

void sem_post(int fd)
{
    char buf = '.';
    write_all(fd, &buf, 1);
}

void handle_sigint_parent(int sig)
{
    (void)sig;
    shutdown_flag = 1;
}

void handle_sigint_child(int sig)
{
    (void)sig;
    shutdown_flag = 1;
}

struct Pipes {
    int cpu[2];
    int gpu[2];
    int env_slots[2];
    int results[2];
};

void run_test(int id, const std::string& test_name, const Config& cfg, const Pipes& pipes, int policy_id)
{
    struct sigaction sa;
    sa.sa_handler = handle_sigint_child;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGINT, &sa, NULL);

    int p_env_in[2], p_env_out[2];
    int p_pol_in[2], p_pol_out[2];

    if (pipe(p_env_in) == -1 || pipe(p_env_out) == -1 || pipe(p_pol_in) == -1 || pipe(p_pol_out) == -1)
        syserr("pipe");

    sem_wait(pipes.cpu[0]);

    // Env
    pid_t pid_env = fork();
    if (pid_env == -1)
        syserr("fork env");

    if (pid_env == 0) {
        if (dup2(p_env_in[0], STDIN_FILENO) == -1)
            syserr("dup2 env in");
        if (dup2(p_env_out[1], STDOUT_FILENO) == -1)
            syserr("dup2 env out");

        close(p_env_in[0]);
        close(p_env_in[1]);
        close(p_env_out[0]);
        close(p_env_out[1]);
        close(p_pol_in[0]);
        close(p_pol_in[1]);
        close(p_pol_out[0]);
        close(p_pol_out[1]);

        std::vector<const char*> args;
        args.push_back(cfg.env_path);
        args.push_back(test_name.c_str());
        for (auto arg : cfg.extra_args)
            args.push_back(arg);
        args.push_back(nullptr);

        sigset_t empty_mask;
        sigemptyset(&empty_mask);
        sigprocmask(SIG_SETMASK, &empty_mask, NULL);
        signal(SIGPIPE, SIG_DFL);

        execv(cfg.env_path, (char* const*)args.data());
        syserr("execv env");
    }

    // Policy
    pid_t pid_pol = fork();
    if (pid_pol == -1)
        syserr("fork policy");

    if (pid_pol == 0) {
        if (dup2(p_pol_in[0], STDIN_FILENO) == -1)
            syserr("dup2 pol in");
        if (dup2(p_pol_out[1], STDOUT_FILENO) == -1)
            syserr("dup2 pol out");

        close(p_env_in[0]);
        close(p_env_in[1]);
        close(p_env_out[0]);
        close(p_env_out[1]);
        close(p_pol_in[0]);
        close(p_pol_in[1]);
        close(p_pol_out[0]);
        close(p_pol_out[1]);

        std::string pid_str = std::to_string(policy_id);
        std::vector<const char*> args;
        args.push_back(cfg.policy_path);
        args.push_back(pid_str.c_str());
        for (auto arg : cfg.extra_args)
            args.push_back(arg);
        args.push_back(nullptr);

        sigset_t empty_mask;
        sigemptyset(&empty_mask);
        sigprocmask(SIG_SETMASK, &empty_mask, NULL);
        signal(SIGPIPE, SIG_DFL);

        execv(cfg.policy_path, (char* const*)args.data());
        syserr("execv policy");
    }

    close(p_env_in[0]);
    close(p_env_out[1]);
    close(p_pol_in[0]);
    close(p_pol_out[1]);

    int fd_env_write = p_env_in[1];
    int fd_env_read = p_env_out[0];
    int fd_pol_write = p_pol_in[1];
    int fd_pol_read = p_pol_out[0];

    std::vector<char> state_buf(STATE_SIZE + 1);
    std::vector<char> action_buf(ACTION_SIZE + 1);

    while (!shutdown_flag) {
        ssize_t n = read(fd_env_read, state_buf.data(), STATE_SIZE + 1);
        if (n <= 0)
            break;

        sem_post(pipes.cpu[1]);

        if (state_buf[0] == 'T') {
            std::string res_fname = "res_" + std::to_string(id);
            FILE* f = fopen(res_fname.c_str(), "w");
            if (f) {
                fprintf(f, "%s %.*s", test_name.c_str(), (int)STATE_SIZE + 1, state_buf.data());
                fclose(f);
            }
            write_all(pipes.results[1], &id, sizeof(id));
            break;
        }

        // Policy Phase
        sem_wait(pipes.gpu[0]);
        sem_wait(pipes.cpu[0]);

        write_all(fd_pol_write, state_buf.data(), STATE_SIZE + 1);
        read_all(fd_pol_read, action_buf.data(), ACTION_SIZE + 1);

        sem_post(pipes.gpu[1]);

        //  Env Phase
        write_all(fd_env_write, action_buf.data(), ACTION_SIZE + 1);
    }

    close(fd_env_write);
    close(fd_env_read);
    close(fd_pol_write);
    close(fd_pol_read);

    while (waitpid(pid_env, nullptr, 0) == -1 && errno == EINTR);
    while (waitpid(pid_pol, nullptr, 0) == -1 && errno == EINTR);

    sem_post(pipes.env_slots[1]);
    exit(0);
}

void run_printer(int read_fd)
{
    std::map<int, bool> ready;
    int next_expected = 0;

    while (true) {
        int id;
        ssize_t n = read(read_fd, &id, sizeof(id));
        if (n <= 0)
            break;

        ready[id] = true;

        while (ready.count(next_expected)) {
            std::string fname = "res_" + std::to_string(next_expected);
            FILE* f = fopen(fname.c_str(), "r");
            if (f) {
                char buffer[4096];
                size_t bytes;
                while ((bytes = fread(buffer, 1, sizeof(buffer), f)) > 0) {
                    fwrite(buffer, 1, bytes, stdout);
                }
                fclose(f);
                unlink(fname.c_str());
            }
            ready.erase(next_expected);
            next_expected++;
        }
    }
}

int main(int argc, char* argv[])
{
    if (argc < 6) {
        fprintf(stderr, "Usage: %s <policy> <env> <maxPol> <maxCall> <maxEnv> [args...]\n", argv[0]);
        return 1;
    }

    signal(SIGPIPE, SIG_IGN);

    Config cfg;
    cfg.policy_path = argv[1];
    cfg.env_path = argv[2];
    cfg.max_concurrent_policy_calls = atoi(argv[3]);
    cfg.max_concurrent_calls = atoi(argv[4]);
    cfg.max_active_environments = atoi(argv[5]);
    for (int i = 6; i < argc; ++i)
        cfg.extra_args.push_back(argv[i]);

    Pipes pipes;
    sem_init(pipes.cpu, cfg.max_concurrent_calls);
    sem_init(pipes.gpu, cfg.max_concurrent_policy_calls);
    sem_init(pipes.env_slots, cfg.max_active_environments);
    if (pipe(pipes.results) == -1)
        syserr("pipe results");

    set_cloexec(pipes.cpu[0]);
    set_cloexec(pipes.cpu[1]);
    set_cloexec(pipes.gpu[0]);
    set_cloexec(pipes.gpu[1]);
    set_cloexec(pipes.env_slots[0]);
    set_cloexec(pipes.env_slots[1]);
    set_cloexec(pipes.results[0]);
    set_cloexec(pipes.results[1]);

    struct sigaction sa;
    sa.sa_handler = handle_sigint_parent;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGINT, &sa, NULL);

    pid_t printer_pid = fork();
    if (printer_pid == 0) {
        close(pipes.cpu[0]);
        close(pipes.cpu[1]);
        close(pipes.gpu[0]);
        close(pipes.gpu[1]);
        close(pipes.env_slots[0]);
        close(pipes.env_slots[1]);
        close(pipes.results[1]);
        signal(SIGINT, SIG_IGN);
        run_printer(pipes.results[0]);
        exit(0);
    }
    close(pipes.results[0]);

    int test_id = 0;
    int policy_counter = 0;
    std::vector<char> read_buffer(NAME_SIZE + 1);

    while (!shutdown_flag) {
        while (waitpid(-1, nullptr, WNOHANG) > 0)
            ;

        size_t done = 0;
        while (done < NAME_SIZE + 1 && !shutdown_flag) {
            ssize_t n = read(STDIN_FILENO, read_buffer.data() + done, NAME_SIZE + 1 - done);
            if (n < 0) {
                if (errno == EINTR)
                    continue;
                shutdown_flag = 1;
                break;
            }
            if (n == 0)
                goto end_loop;
            done += n;
        }
        if (done < NAME_SIZE + 1)
            break;

        std::string test_name(read_buffer.data(), NAME_SIZE);

        char token;
        ssize_t r = read(pipes.env_slots[0], &token, 1);
        if (r <= 0)
            break;

        pid_t runner = fork();
        if (runner == -1) {
            sem_post(pipes.env_slots[1]);
            break;
        }

        if (runner == 0) {
            run_test(test_id, test_name, cfg, pipes, policy_counter);
        }

        test_id++;
        policy_counter++;
    }

end_loop:
    close(pipes.results[1]);
    if (shutdown_flag)
        kill(0, SIGINT);

    while (true) {
        int status;
        pid_t p = wait(&status);
        if (p == -1) {
            if (errno == ECHILD)
                break;
            if (errno == EINTR)
                continue;
            break;
        }
    }

    if (shutdown_flag) {
        for (int i = 0; i <= test_id; ++i) {
            std::string f = "res_" + std::to_string(i);
            unlink(f.c_str());
        }
    }

    return shutdown_flag ? 2 : 0;
}