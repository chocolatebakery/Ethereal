/*
  Ethereal is a UCI chess playing engine authored by Andrew Grant.
  <https://github.com/AndyGrant/Ethereal>     <andrew@grantnet.us>

  Ethereal is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.

  Ethereal is distributed in the hope that it will be useful,
  but WITHOUT ANY WARRANTY; without even the implied warranty of
  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
  GNU General Public License for more details.

  You should have received a copy of the GNU General Public License
  along with this program.  If not, see <http://www.gnu.org/licenses/>.
*/

#if defined(__linux__)
    #define _GNU_SOURCE
#endif

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "process.h"

#if defined(_WIN32) || defined(_WIN64)

#include <windows.h>

struct Process {
    HANDLE process, input, output;
    char data[4096]; DWORD start, end;
};

static HANDLE JobHandle = NULL;

bool process_self_path(char *buffer, size_t size) {
    const DWORD length = GetModuleFileNameA(NULL, buffer, (DWORD) size);
    return length > 0 && length < size;
}

static bool append_argument(char *cmd, size_t size, const char *arg) {

    // Quote every argument. Backslashes are only special if a quote follows them

    size_t n = strlen(cmd), slashes = 0;
    if (n + 2 * strlen(arg) + 4 >= size) return false;

    if (n) cmd[n++] = ' ';
    cmd[n++] = '"';

    for (; *arg; arg++) {
        if (*arg == '\\') slashes++;
        else {
            if (*arg == '"') for (slashes++; slashes; slashes--) cmd[n++] = '\\';
            slashes = 0;
        }
        cmd[n++] = *arg;
    }

    while (slashes--) cmd[n++] = '\\';
    cmd[n++] = '"'; cmd[n] = '\0';
    return true;
}

Process* process_spawn(char *const argv[], bool pipes) {

    char cmd[32768] = {0}, path[MAX_PATH];
    HANDLE inRead = NULL, inWrite = NULL, outRead = NULL, outWrite = NULL;
    SECURITY_ATTRIBUTES attributes = { sizeof(attributes), NULL, TRUE };
    STARTUPINFOA startup = { .cb = sizeof(startup) };
    PROCESS_INFORMATION info;

    // CreateProcess does not accept relative paths when they have forward slashes
    const DWORD length = strpbrk(argv[0], "/\\") ? GetFullPathNameA(argv[0], sizeof(path), path, NULL) : 0;
    if (length >= sizeof(path)) return NULL;

    for (int i = 0; argv[i] != NULL; i++)
        if (!append_argument(cmd, sizeof(cmd), i == 0 && length ? path : argv[i])) return NULL;

    // Everything in the Job is killed when we exit and the handle is closed
    if (JobHandle == NULL) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {0};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        JobHandle = CreateJobObjectA(NULL, NULL);
        SetInformationJobObject(JobHandle, JobObjectExtendedLimitInformation, &limits, sizeof(limits));
    }

    if (pipes) {
        if (   !CreatePipe(&inRead, &inWrite, &attributes, 0)
            || !CreatePipe(&outRead, &outWrite, &attributes, 0)) return NULL;
        SetHandleInformation(inWrite, HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(outRead, HANDLE_FLAG_INHERIT, 0);
        startup.dwFlags    = STARTF_USESTDHANDLES;
        startup.hStdInput  = inRead;
        startup.hStdOutput = outWrite;
        startup.hStdError  = outWrite;
    }

    // Start suspended, to be sure that the child cannot escape from the Job
    const BOOL okay = CreateProcessA(NULL, cmd, NULL, NULL, TRUE, CREATE_SUSPENDED, NULL, NULL, &startup, &info);

    if (pipes) CloseHandle(inRead), CloseHandle(outWrite);

    if (!okay) {
        if (pipes) CloseHandle(inWrite), CloseHandle(outRead);
        return NULL;
    }

    AssignProcessToJobObject(JobHandle, info.hProcess);
    ResumeThread(info.hThread);
    CloseHandle(info.hThread);

    Process *process = calloc(1, sizeof(Process));
    process->process = info.hProcess;
    process->input   = inWrite;
    process->output  = outRead;
    return process;
}

bool process_write(Process *process, const char *text) {
    DWORD written, length = (DWORD) strlen(text);
    return WriteFile(process->input, text, length, &written, NULL) && written == length;
}

static bool fill_buffer(Process *process, int timeout_ms) {

    // Anonymous pipes cannot be waited on, so we have to poll them
    const ULONGLONG deadline = GetTickCount64() + timeout_ms;

    for (int spins = 0; ; spins++) {

        DWORD available = 0;
        if (!PeekNamedPipe(process->output, NULL, 0, NULL, &available, NULL)) return false;

        if (available) {
            process->start = 0;
            return ReadFile(process->output, process->data, sizeof(process->data), &process->end, NULL)
                && process->end > 0;
        }

        if (GetTickCount64() >= deadline) return false;
        if (spins < 1000) SwitchToThread(); else Sleep(1);
    }
}

int process_wait(Process *process) {
    DWORD code = 1;
    WaitForSingleObject(process->process, INFINITE);
    GetExitCodeProcess(process->process, &code);
    CloseHandle(process->process);
    if (process->input ) CloseHandle(process->input);
    if (process->output) CloseHandle(process->output);
    free(process);
    return (int) code;
}

void process_kill(Process *process) {
    TerminateProcess(process->process, 1);
    process_wait(process);
}

#else

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#if defined(__linux__)
    #include <sys/prctl.h>
#elif defined(__APPLE__)
    #include <mach-o/dyld.h>
#endif

struct Process {
    pid_t process; int input, output;
    char data[4096]; size_t start, end;
};

bool process_self_path(char *buffer, size_t size) {
#if defined(__APPLE__)
    uint32_t length = size;
    return _NSGetExecutablePath(buffer, &length) == 0;
#else
    const ssize_t length = readlink("/proc/self/exe", buffer, size - 1);
    if (length <= 0) return false;
    buffer[length] = '\0';
    return true;
#endif
}

Process* process_spawn(char *const argv[], bool pipes) {

    int in[2] = {-1, -1}, out[2] = {-1, -1};

    if (pipes) {
        if (pipe(in) || pipe(out)) return NULL;
        for (int i = 0; i < 2; i++)
            fcntl(in[i], F_SETFD, FD_CLOEXEC), fcntl(out[i], F_SETFD, FD_CLOEXEC);
        signal(SIGPIPE, SIG_IGN);
    }

    fflush(stdout);
    const pid_t parent = getpid(), pid = fork();
    if (pid < 0) return NULL;

    if (pid == 0) {

        #if defined(__linux__)
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        #endif
        if (getppid() != parent) _exit(127);

        if (pipes) dup2(in[0], 0), dup2(out[1], 1), dup2(out[1], 2);
        execv(argv[0], argv);
        _exit(127);
    }

    if (pipes) close(in[0]), close(out[1]);

    Process *process = calloc(1, sizeof(Process));
    process->process = pid;
    process->input   = in[1];
    process->output  = out[0];
    return process;
}

bool process_write(Process *process, const char *text) {

    size_t length = strlen(text);

    while (length) {
        const ssize_t written = write(process->input, text, length);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) return false;
        text += written; length -= written;
    }

    return true;
}

static bool fill_buffer(Process *process, int timeout_ms) {

    struct pollfd fd = { .fd = process->output, .events = POLLIN };
    int result;

    while ((result = poll(&fd, 1, timeout_ms)) < 0 && errno == EINTR);
    if (result <= 0) return false;

    const ssize_t length = read(process->output, process->data, sizeof(process->data));
    process->start = 0, process->end = length > 0 ? length : 0;
    return length > 0;
}

int process_wait(Process *process) {
    int status = 0;
    while (waitpid(process->process, &status, 0) < 0 && errno == EINTR);
    if (process->input  >= 0) close(process->input);
    if (process->output >= 0) close(process->output);
    free(process);
    return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}

void process_kill(Process *process) {
    kill(process->process, SIGKILL);
    process_wait(process);
}

#endif

bool process_read_line(Process *process, char *buffer, size_t size, int timeout_ms) {

    // Returns false on a timeout, or once the program has closed its output. Any
    // characters which do not fit inside of the buffer are dropped from the line

    size_t length = 0;

    while (true) {

        if (process->start == process->end && !fill_buffer(process, timeout_ms))
            return false;

        const char ch = process->data[process->start++];
        if (ch == '\n') break;
        if (ch != '\r' && length + 1 < size) buffer[length++] = ch;
    }

    buffer[length] = '\0';
    return true;
}
