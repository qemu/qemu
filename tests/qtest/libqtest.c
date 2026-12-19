/*
 * QTest
 *
 * Copyright IBM, Corp. 2012
 * Copyright Red Hat, Inc. 2012
 * Copyright SUSE LINUX Products GmbH 2013
 *
 * Authors:
 *  Anthony Liguori   <aliguori@us.ibm.com>
 *  Paolo Bonzini     <pbonzini@redhat.com>
 *  Andreas Färber    <afaerber@suse.de>
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#include "qemu/osdep.h"

#ifndef _WIN32
#include <sys/socket.h>
#include <sys/wait.h>
#include <sys/un.h>
#endif /* _WIN32 */

#include "libqtest.h"
#include "libqmp.h"
#include "qemu/accel.h"
#include "qemu/bswap.h"
#include "qemu/ctype.h"
#include "qemu/cutils.h"
#include "qemu/exit-with-parent.h"
#include "qemu/sockets.h"
#include "qobject/qdict.h"
#include "qobject/qjson.h"
#include "qobject/qlist.h"
#include "qobject/qstring.h"
#include "qobject/qbool.h"

#define ACCEPT_TIMEOUT_MS 250
#define ACCEPT_RETRIES (4 * 50)

#ifndef _WIN32
# define CMD_EXEC   "exec "
# define DEV_STDERR "/dev/fd/2"
# define DEV_NULL   "/dev/null"
#else
# define CMD_EXEC   ""
# define DEV_STDERR "2"
# define DEV_NULL   "nul"
#endif

#define WAITPID_TIMEOUT 30

typedef void (*QTestSendFn)(QTestState *s, const char *buf);
typedef void (*ExternalSendFn)(void *s, const char *buf);
typedef GString* (*QTestRecvFn)(QTestState *);

typedef struct QTestClientTransportOps {
    QTestSendFn     send;      /* for sending qtest commands */

    /*
     * use external_send to send qtest command strings through functions which
     * do not accept a QTestState as the first parameter.
     */
    ExternalSendFn  external_send;

    QTestRecvFn     recv_line; /* for receiving qtest command responses */
} QTestTransportOps;

struct QTestState
{
    int fd;
    int qmp_fd;
    int sock;
    int qmpsock;
    pid_t qemu_pid;  /* our child QEMU process */
    int wstatus;
#ifdef _WIN32
    DWORD exit_code;
#endif
    int expected_status;
    bool big_endian;
    GArray *irq_level;
    GString *rx;
    QTestTransportOps ops;
    GList *pending_events;
    QTestQMPEventCallback eventCB;
    void *eventData;
};

static GHookList abrt_hooks;
static void (*sighandler_old)(int);
static bool silence_spawn_log;

static int qtest_query_target_endianness(QTestState *s);

static void qtest_client_socket_send(QTestState*, const char *buf);
static void socket_send(int fd, const char *buf, size_t size);

static GString *qtest_client_socket_recv_line(QTestState *);

static void qtest_client_set_tx_handler(QTestState *s, QTestSendFn send);
static void qtest_client_set_rx_handler(QTestState *s, QTestRecvFn recv);

static int init_socket(const char *socket_path)
{
    int sock = qtest_socket_server(socket_path);
    qemu_set_cloexec(sock);
    return sock;
}

static int qtest_socket_accept(QTestState *s, int sock)
{
    struct sockaddr_un addr;
    socklen_t addrlen;
    int ret = -1;
    size_t i;
#ifndef _WIN32
    struct timeval timeout = { .tv_sec = 0,
                               .tv_usec = ACCEPT_TIMEOUT_MS * 1000ul };
#else
    DWORD timeout = ACCEPT_TIMEOUT_MS;
#endif

    if (setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO,
                   (void *)&timeout, sizeof(timeout))) {
        fprintf(stderr, "%s failed to set SO_RCVTIMEO: %s\n",
                __func__, strerror(errno));
        return -1;
    }

    for (i = 0; i < ACCEPT_RETRIES ; i++) {
        if (!qtest_probe_child(s)) {
            fprintf(stderr,
                    "child process unexpectedly exited, skipping socket accept\n");
            return -1;
        }

        addrlen = sizeof(addr);
        ret = accept(sock, (struct sockaddr *)&addr, &addrlen);
        if (ret == -1 && (errno == EINTR || errno == EAGAIN)) {
            continue;
        }
        break;
    }
    if (ret == -1) {
        fprintf(stderr, "%s failed: %s\n", __func__, strerror(errno));
    }

    return ret;
}

pid_t qtest_pid(QTestState *s)
{
    return s->qemu_pid;
}

bool qtest_probe_child(QTestState *s)
{
    pid_t pid = s->qemu_pid;

    if (pid != -1) {
#ifndef _WIN32
        pid = waitpid(pid, &s->wstatus, WNOHANG);
        if (pid == 0) {
            return true;
        }
#else
        GetExitCodeProcess((HANDLE)pid, &s->exit_code);
        if (s->exit_code == STILL_ACTIVE) {
            return true;
        }
        CloseHandle((HANDLE)pid);
#endif
        s->qemu_pid = -1;
        qtest_remove_abrt_handler(s);
    }
    return false;
}

void qtest_set_expected_status(QTestState *s, int status)
{
    s->expected_status = status;
}

static void qtest_check_status(QTestState *s)
{
    assert(s->qemu_pid == -1);

    /*
     * Check whether qemu exited with expected exit status; anything else is
     * fishy and should be logged with as much detail as possible.
     */
#ifndef _WIN32
    int wstatus = s->wstatus;
    if (WIFEXITED(wstatus) && WEXITSTATUS(wstatus) != s->expected_status) {
        fprintf(stderr, "%s:%d: kill_qemu() tried to terminate QEMU "
                "process but encountered exit status %d (expected %d)\n",
                __FILE__, __LINE__, WEXITSTATUS(wstatus), s->expected_status);
        abort();
    } else if (WIFSIGNALED(wstatus)) {
        int sig = WTERMSIG(wstatus);
        const char *signame = strsignal(sig) ?: "unknown ???";
        const char *dump = WCOREDUMP(wstatus) ? " (core dumped)" : "";

        fprintf(stderr, "%s:%d: kill_qemu() detected QEMU death "
                "from signal %d (%s)%s\n",
                __FILE__, __LINE__, sig, signame, dump);
        abort();
    }
#else
    if (s->exit_code != s->expected_status) {
        fprintf(stderr, "%s:%d: kill_qemu() tried to terminate QEMU "
                "process but encountered exit status %ld (expected %d)\n",
                __FILE__, __LINE__, s->exit_code, s->expected_status);
        abort();
    }
#endif
}

void qtest_system_reset_nowait(QTestState *s)
{
    /* Request the system reset, but do not wait for it to complete */
    qtest_qmp_assert_success(s, "{'execute': 'system_reset' }");
}

void qtest_system_reset(QTestState *s)
{
    qtest_system_reset_nowait(s);
    /*
     * Wait for the RESET event, which is sent once the system reset
     * has actually completed.
     */
    qtest_qmp_eventwait(s, "RESET");
}

void qtest_wait_qemu(QTestState *s)
{
    if (s->qemu_pid != -1) {
#ifndef _WIN32
        pid_t pid;
        uint64_t end;

        /* poll for a while until sending SIGKILL */
        end = g_get_monotonic_time() + WAITPID_TIMEOUT * G_TIME_SPAN_SECOND;

        do {
            pid = waitpid(s->qemu_pid, &s->wstatus, WNOHANG);
            if (pid != 0) {
                break;
            }
            g_usleep(100 * 1000);
        } while (g_get_monotonic_time() < end);

        if (pid == 0) {
            kill(s->qemu_pid, SIGKILL);
            pid = RETRY_ON_EINTR(waitpid(s->qemu_pid, &s->wstatus, 0));
        }

        assert(pid == s->qemu_pid);
#else
        DWORD ret;

        ret = WaitForSingleObject((HANDLE)s->qemu_pid, INFINITE);
        assert(ret == WAIT_OBJECT_0);
        GetExitCodeProcess((HANDLE)s->qemu_pid, &s->exit_code);
        CloseHandle((HANDLE)s->qemu_pid);
#endif

        s->qemu_pid = -1;
        qtest_remove_abrt_handler(s);
    }
    qtest_check_status(s);
}

void qtest_kill_qemu(QTestState *s)
{
    /* Skip wait if qtest_probe_child() already reaped */
    if (s->qemu_pid != -1) {
#ifndef _WIN32
        kill(s->qemu_pid, SIGTERM);
#else
        TerminateProcess((HANDLE)s->qemu_pid, s->expected_status);
#endif
        qtest_wait_qemu(s);
        return;
    }

    qtest_check_status(s);
}

static void kill_qemu_hook_func(void *s)
{
    qtest_kill_qemu(s);
}

static void sigabrt_handler(int signo)
{
    g_hook_list_invoke(&abrt_hooks, FALSE);
}

static void setup_sigabrt_handler(void)
{
    sighandler_old = signal(SIGABRT, sigabrt_handler);
}

static void cleanup_sigabrt_handler(void)
{
    signal(SIGABRT, sighandler_old);
}

static bool hook_list_is_empty(GHookList *hook_list)
{
    GHook *hook = g_hook_first_valid(hook_list, TRUE);

    if (!hook) {
        return true;
    }

    g_hook_unref(hook_list, hook);
    return false;
}

void qtest_add_abrt_handler(GHookFunc fn, const void *data)
{
    GHook *hook;

    if (!abrt_hooks.is_setup) {
        g_hook_list_init(&abrt_hooks, sizeof(GHook));
    }

    /* Only install SIGABRT handler once */
    if (hook_list_is_empty(&abrt_hooks)) {
        setup_sigabrt_handler();
    }

    hook = g_hook_alloc(&abrt_hooks);
    hook->func = fn;
    hook->data = (void *)data;

    g_hook_prepend(&abrt_hooks, hook);
}

void qtest_remove_abrt_handler(void *data)
{
    GHook *hook = g_hook_find_data(&abrt_hooks, TRUE, data);

    if (!hook) {
        return;
    }

    g_hook_destroy_link(&abrt_hooks, hook);

    /* Uninstall SIGABRT handler on last instance */
    if (hook_list_is_empty(&abrt_hooks)) {
        cleanup_sigabrt_handler();
    }
}

const char *qtest_qemu_binary(const char *var)
{
    const char *qemu_bin;

    if (var) {
        qemu_bin = getenv(var);
        if (qemu_bin) {
            return qemu_bin;
        }
    }

    qemu_bin = getenv("QTEST_QEMU_BINARY");
    if (!qemu_bin) {
        fprintf(stderr, "Environment variable QTEST_QEMU_BINARY required\n");
        exit(1);
    }

    return qemu_bin;
}

#ifdef _WIN32
static pid_t qtest_create_process(char *cmd)
{
    STARTUPINFO si;
    PROCESS_INFORMATION pi;
    BOOL ret;

    ZeroMemory(&si, sizeof(si));
    si.cb = sizeof(si);
    ZeroMemory(&pi, sizeof(pi));

    ret = CreateProcess(NULL,   /* module name */
                        cmd,    /* command line */
                        NULL,   /* process handle not inheritable */
                        NULL,   /* thread handle not inheritable */
                        FALSE,  /* set handle inheritance to FALSE */
                        0,      /* No creation flags */
                        NULL,   /* use parent's environment block */
                        NULL,   /* use parent's starting directory */
                        &si,    /* pointer to STARTUPINFO structure */
                        &pi     /* pointer to PROCESS_INFORMATION structure */
                        );
    if (ret == 0) {
        fprintf(stderr, "%s:%d: unable to create a new process (%s)\n",
                __FILE__, __LINE__, strerror(GetLastError()));
        abort();
    }

    return (pid_t)pi.hProcess;
}
#endif /* _WIN32 */

static QTestState *qtest_create_test_state(int pid)
{
    QTestState *s = g_new0(QTestState, 1);

    s->qemu_pid = pid;
    qtest_add_abrt_handler(kill_qemu_hook_func, s);
    return s;
}

static QTestState *qtest_spawn_qemu(const char *qemu_bin, const char *args,
                                    void *opaque)
{
    int pid;
    g_autoptr(GString) command = g_string_new("");

    g_string_printf(command, CMD_EXEC "%s %s", qemu_bin, args);

    if (!silence_spawn_log) {
        g_test_message("starting QEMU: %s", command->str);
    }

#ifndef _WIN32
    pid = fork();
    if (pid == 0) {
        execlp("/bin/sh", "sh", "-c", command->str, NULL);
        exit(1);
    }
#else
    pid = qtest_create_process(command->str);
#endif /* _WIN32 */

    return qtest_create_test_state(pid);
}

static char *qtest_socket_path(const char *suffix)
{
    return g_strdup_printf("%s/qtest-%d.%s", g_get_tmp_dir(), getpid(), suffix);
}

gchar *qtest_qemu_args(const char *extra_args)
{
    g_autofree gchar *socket_path = qtest_socket_path("sock");
    g_autofree gchar *qmp_socket_path = qtest_socket_path("qmp");
    const char *args_from_env = g_getenv("QTEST_QEMU_ARGS");

    gchar *args = g_strdup_printf(
                      "-qtest unix:%s "
                      "-qtest-log %s "
                      "-chardev socket,path=%s,id=char0 "
                      "-object monitor-qmp,id=qmp0,chardev=char0 "
                      "-display none "
                      "-audio none "
                      "%s "
                      "%s "
                      "%s "
                      "-accel qtest",

                      socket_path,
                      qtest_verbose("qtest") ? DEV_STDERR : DEV_NULL,
                      qmp_socket_path,
                      can_exit_with_parent() ?
                      "-run-with exit-with-parent=on" : "",
                      extra_args ?: "",
                      args_from_env ?: "");

    return args;
}

typedef QTestState *(*qtest_qemu_spawn_func)(const char *qemu_bin,
                                             const char *extra_args,
                                             void *opaque);

static QTestState *qtest_init_internal(const char *qemu_bin,
                                       const char *extra_args,
                                       bool do_connect,
                                       qtest_qemu_spawn_func spawn,
                                       void *opaque)
{
    QTestState *s;
    int sock, qmpsock;
    g_autofree gchar *socket_path = qtest_socket_path("sock");
    g_autofree gchar *qmp_socket_path = qtest_socket_path("qmp");
    g_autofree gchar *args = qtest_qemu_args(extra_args);

    /*
     * It's possible that if an earlier test run crashed it might
     * have left a stale unix socket lying around. Delete any
     * stale old socket to avoid spurious test failures with
     * tests/libqtest.c:70:init_socket: assertion failed (ret != -1): (-1 != -1)
     */
    unlink(socket_path);
    unlink(qmp_socket_path);

    socket_init();
    sock = init_socket(socket_path);
    qmpsock = init_socket(qmp_socket_path);

    s = spawn(qemu_bin, args, opaque);

    qtest_client_set_rx_handler(s, qtest_client_socket_recv_line);
    qtest_client_set_tx_handler(s, qtest_client_socket_send);

    s->rx = g_string_new("");
    s->irq_level = g_array_new(false, true, sizeof(bool));

    s->fd = -1;
    s->qmp_fd = -1;
    s->sock = sock;
    s->qmpsock = qmpsock;
    if (do_connect) {
        qtest_connect(s);
    }

    /*
     * Stopping QEMU for debugging is not supported on Windows.
     *
     * Using DebugActiveProcess() API can suspend the QEMU process,
     * but gdb cannot attach to the process. Using the undocumented
     * NtSuspendProcess() can suspend the QEMU process and gdb can
     * attach to the process, but gdb cannot resume it.
     */
#ifndef _WIN32
    if (getenv("QTEST_STOP")) {
        kill(s->qemu_pid, SIGSTOP);
    }
#endif

   return s;
}

void qtest_connect(QTestState *s)
{
    g_autofree gchar *socket_path = qtest_socket_path("sock");
    g_autofree gchar *qmp_socket_path = qtest_socket_path("qmp");

    g_assert(s->sock >= 0 && s->qmpsock >= 0);
    s->fd = qtest_socket_accept(s, s->sock);
    if (s->fd >= 0) {
        s->qmp_fd = qtest_socket_accept(s, s->qmpsock);
    }
    unlink(socket_path);
    unlink(qmp_socket_path);
    g_assert(s->fd >= 0 && s->qmp_fd >= 0);
    close(s->sock);
    close(s->qmpsock);
    s->sock = s->qmpsock = -1;
    /* ask endianness of the target */
    s->big_endian = qtest_query_target_endianness(s);
}

QTestState *qtest_init_without_qmp_handshake(const char *extra_args)
{
    return qtest_init_internal(qtest_qemu_binary(NULL), extra_args, true,
                               qtest_spawn_qemu, NULL);
}

void qtest_qmp_handshake(QTestState *s, QList *capabilities)
{
    /* Read the QMP greeting and then do the handshake */
    QDict *greeting = qtest_qmp_receive(s);
    qobject_unref(greeting);

    if (capabilities) {
        qtest_qmp_assert_success(s,
                                 "{ 'execute': 'qmp_capabilities', "
                                 "'arguments': { 'enable': %p } }",
                                 qobject_ref(capabilities));
    } else {
        qtest_qmp_assert_success(s, "{ 'execute': 'qmp_capabilities' }");
    }
}

QTestState *qtest_init_ext(const char *var, const char *extra_args,
                           QList *capabilities, bool do_connect)
{
    QTestState *s = qtest_init_internal(qtest_qemu_binary(var), extra_args,
                                        do_connect, qtest_spawn_qemu, NULL);

    if (do_connect) {
        qtest_qmp_handshake(s, capabilities);
    } else {
        /*
         * If the connection is delayed, the capabilities must be set
         * at that moment.
         */
        assert(!capabilities);
    }
    return s;
}

static QTestState *qtest_attach_qemu(const char *qemu_bin,
                                     const char *extra_args,
                                     void *opaque)
{
    int pid = *(int *)opaque;
    return qtest_create_test_state(pid);
}

QTestState *qtest_init_after_exec(QTestState *qts)
{
    void *opaque = (void *)&qts->qemu_pid;
    QTestState *s;

    s = qtest_init_internal(NULL, NULL, true, qtest_attach_qemu, opaque);
    qts->qemu_pid = -1;
    qtest_qmp_handshake(s, NULL);
    return s;
}

QTestState *qtest_init(const char *extra_args)
{
    return qtest_init_ext(NULL, extra_args, NULL, true);
}

QTestState *qtest_vinitf(const char *fmt, va_list ap)
{
    char *args = g_strdup_vprintf(fmt, ap);
    QTestState *s;

    s = qtest_init(args);
    g_free(args);
    return s;
}

QTestState *qtest_initf(const char *fmt, ...)
{
    va_list ap;
    QTestState *s;

    va_start(ap, fmt);
    s = qtest_vinitf(fmt, ap);
    va_end(ap);
    return s;
}

QTestState *qtest_init_with_serial(const char *extra_args, int *sock_fd)
{
    int sock_fd_init;
    g_autofree char *sock_dir = NULL;
    char *sock_path;
    QTestState *qts;

    sock_dir = g_dir_make_tmp("qtest-serial-XXXXXX", NULL);
    g_assert_true(sock_dir != NULL);
    sock_path = g_strdup_printf("%s/sock", sock_dir);

    socket_init();
    sock_fd_init = init_socket(sock_path);

    qts = qtest_initf("-chardev socket,id=s0,path=%s -serial chardev:s0 %s",
                      sock_path, extra_args);

    *sock_fd = qtest_socket_accept(qts, sock_fd_init);

    close(sock_fd_init);
    unlink(sock_path);
    g_free(sock_path);
    rmdir(sock_dir);

    g_assert_true(*sock_fd >= 0);

    return qts;
}

void qtest_quit(QTestState *s)
{
    qtest_remove_abrt_handler(s);

    qtest_kill_qemu(s);
    close(s->fd);
    close(s->qmp_fd);
    g_string_free(s->rx, true);
    g_array_unref(s->irq_level);

    for (GList *it = s->pending_events; it != NULL; it = it->next) {
        qobject_unref((QDict *)it->data);
    }

    g_list_free(s->pending_events);

    g_free(s);
}

static void socket_send(int fd, const char *buf, size_t size)
{
    ssize_t res = qemu_send_full(fd, buf, size);

    assert(res == size);
}

static void qtest_client_socket_send(QTestState *s, const char *buf)
{
    socket_send(s->fd, buf, strlen(buf));
}

static void G_GNUC_PRINTF(2, 3) qtest_sendf(QTestState *s, const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    gchar *str = g_strdup_vprintf(fmt, ap);
    va_end(ap);

    s->ops.send(s, str);
    g_free(str);
}

static GString *qtest_client_socket_recv_line(QTestState *s)
{
    GString *line;
    size_t offset;
    char *eol;

    while ((eol = strchr(s->rx->str, '\n')) == NULL) {
        ssize_t len;
        char buffer[1024];

        len = recv(s->fd, buffer, sizeof(buffer), 0);
        if (len == -1 && errno == EINTR) {
            continue;
        }

        if (len == -1 || len == 0) {
            fprintf(stderr, "Broken pipe\n");
            abort();
        }

        g_string_append_len(s->rx, buffer, len);
    }

    offset = eol - s->rx->str;
    line = g_string_new_len(s->rx->str, offset);
    g_string_erase(s->rx, 0, offset + 1);

    return line;
}

static gchar **qtest_rsp_words(QTestState *s)
{
    GString *line;
    gchar **words;

redo:
    line = s->ops.recv_line(s);
    words = g_strsplit(line->str, " ", 0);
    g_string_free(line, TRUE);

    if (strcmp(words[0], "IRQ") == 0) {
        long irq;
        int ret;

        g_assert(words[1] != NULL);
        g_assert(words[2] != NULL);

        ret = qemu_strtol(words[2], NULL, 0, &irq);
        g_assert(!ret);
        g_assert_cmpint(irq, >=, 0);

        if (s->irq_level->len <= irq) {
            g_array_set_size(s->irq_level, irq + 1);
        }
        if (strcmp(words[1], "raise") == 0) {
            g_array_index(s->irq_level, bool, irq) = true;
        } else {
            g_array_index(s->irq_level, bool, irq) = false;
        }

        g_strfreev(words);
        goto redo;
    }

    g_assert(words[0] != NULL);

    return words;
}

static gchar **qtest_rsp_args(QTestState *s, int expected_args)
{
    gchar **words = qtest_rsp_words(s);
    int i;

    g_assert_cmpstr(words[0], ==, "OK");

    for (i = 0; i < expected_args; i++) {
        g_assert(words[i] != NULL);
    }

    return words;
}

gchar **qtest_raw_cmd(QTestState *s, const char *fmt, ...)
{
    va_list ap;
    gchar *str;

    va_start(ap, fmt);
    str = g_strdup_vprintf(fmt, ap);
    va_end(ap);

    s->ops.send(s, str);
    g_free(str);

    return qtest_rsp_words(s);
}

void qtest_cmd_assert_response(QTestState *s, const char *expected,
                               const char *fmt, ...)
{
    va_list ap;
    g_autofree gchar *cmd = NULL;
    g_autofree gchar *line = NULL;
    g_auto(GStrv) response = NULL;

    va_start(ap, fmt);
    cmd = g_strdup_vprintf(fmt, ap);
    va_end(ap);

    response = qtest_raw_cmd(s, "%s", cmd);
    line = g_strjoinv(" ", response);
    g_assert_cmpstr(line, ==, expected);
}

void qtest_cmd_assert_failure(QTestState *s, const char *fmt, ...)
{
    va_list ap;
    g_autofree gchar *cmd = NULL;
    g_auto(GStrv) response = NULL;

    va_start(ap, fmt);
    cmd = g_strdup_vprintf(fmt, ap);
    va_end(ap);

    response = qtest_raw_cmd(s, "%s", cmd);
    g_assert_cmpstr(response[0], ==, "ERR");
}

static void qtest_rsp(QTestState *s)
{
    gchar **words = qtest_rsp_args(s, 0);

    g_strfreev(words);
}

static void qtest_rsp_assert_failure(QTestState *s)
{
    gchar **words = qtest_rsp_words(s);

    g_assert_cmpstr(words[0], ==, "ERR");
    g_strfreev(words);
}

static int qtest_query_target_endianness(QTestState *s)
{
    gchar **args;
    int big_endian;

    qtest_sendf(s, "endianness\n");
    args = qtest_rsp_args(s, 1);
    g_assert(strcmp(args[1], "big") == 0 || strcmp(args[1], "little") == 0);
    big_endian = strcmp(args[1], "big") == 0;
    g_strfreev(args);

    return big_endian;
}

QDict *qtest_qmp_receive(QTestState *s)
{
    while (true) {
        QDict *response = qtest_qmp_receive_dict(s);

        if (!qdict_get_try_str(response, "event")) {
            return response;
        }

        if (!s->eventCB ||
            !s->eventCB(s, qdict_get_str(response, "event"),
                        response, s->eventData)) {
            /* Stash the event for a later consumption */
            s->pending_events = g_list_append(s->pending_events, response);
        } else {
            qobject_unref(response);
        }
    }
}

QDict *qtest_qmp_receive_dict(QTestState *s)
{
    g_assert(s->qmp_fd >= 0);
    return qmp_fd_receive(s->qmp_fd);
}

int qtest_socket_server(const char *socket_path)
{
    struct sockaddr_un addr;
    int sock;
    int ret;

    sock = socket(PF_UNIX, SOCK_STREAM, 0);
    g_assert_cmpint(sock, !=, -1);

    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", socket_path);

    ret = RETRY_ON_EINTR(bind(sock, (struct sockaddr *)&addr, sizeof(addr)));
    g_assert_cmpint(ret, !=, -1);
    ret = listen(sock, 1);
    g_assert_cmpint(ret, !=, -1);

    return sock;
}

#ifndef _WIN32
void qtest_qmp_vsend_fds(QTestState *s, int *fds, size_t fds_num,
                         const char *fmt, va_list ap)
{
    g_assert(s->qmp_fd >= 0);
    qmp_fd_vsend_fds(s->qmp_fd, fds, fds_num, fmt, ap);
}
#endif

void qtest_qmp_vsend(QTestState *s, const char *fmt, va_list ap)
{
    g_assert(s->qmp_fd >= 0);
    qmp_fd_vsend(s->qmp_fd, fmt, ap);
}

#ifndef _WIN32
QDict *qtest_vqmp_fds(QTestState *s, int *fds, size_t fds_num,
                      const char *fmt, va_list ap)
{
    qtest_qmp_vsend_fds(s, fds, fds_num, fmt, ap);

    /* Receive reply */
    return qtest_qmp_receive(s);
}
#endif

QDict *qtest_vqmp(QTestState *s, const char *fmt, va_list ap)
{
    qtest_qmp_vsend(s, fmt, ap);

    /* Receive reply */
    return qtest_qmp_receive(s);
}

#ifndef _WIN32
QDict *qtest_qmp_fds(QTestState *s, int *fds, size_t fds_num,
                     const char *fmt, ...)
{
    va_list ap;
    QDict *response;

    va_start(ap, fmt);
    response = qtest_vqmp_fds(s, fds, fds_num, fmt, ap);
    va_end(ap);
    return response;
}
#endif

QDict *qtest_qmp(QTestState *s, const char *fmt, ...)
{
    va_list ap;
    QDict *response;

    va_start(ap, fmt);
    response = qtest_vqmp(s, fmt, ap);
    va_end(ap);
    return response;
}

void qtest_qmp_send(QTestState *s, const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    qtest_qmp_vsend(s, fmt, ap);
    va_end(ap);
}

void qtest_qmp_send_raw(QTestState *s, const char *fmt, ...)
{
    va_list ap;

    g_assert(s->qmp_fd >= 0);
    va_start(ap, fmt);
    qmp_fd_vsend_raw(s->qmp_fd, fmt, ap);
    va_end(ap);
}

void qtest_qmp_set_event_callback(QTestState *s,
                                  QTestQMPEventCallback cb, void *opaque)
{
    s->eventCB = cb;
    s->eventData = opaque;
}

QDict *qtest_qmp_event_ref(QTestState *s, const char *event)
{
    while (s->pending_events) {

        GList *first = s->pending_events;
        QDict *response = (QDict *)first->data;

        s->pending_events = g_list_delete_link(s->pending_events, first);

        if (!strcmp(qdict_get_str(response, "event"), event)) {
            return response;
        }
        qobject_unref(response);
    }
    return NULL;
}

QDict *qtest_qmp_eventwait_ref(QTestState *s, const char *event)
{
    QDict *response = qtest_qmp_event_ref(s, event);

    if (response) {
        return response;
    }

    for (;;) {
        response = qtest_qmp_receive_dict(s);
        if ((qdict_haskey(response, "event")) &&
            (strcmp(qdict_get_str(response, "event"), event) == 0)) {
            return response;
        }
        qobject_unref(response);
    }
}

void qtest_qmp_eventwait(QTestState *s, const char *event)
{
    QDict *response;

    response = qtest_qmp_eventwait_ref(s, event);
    qobject_unref(response);
}

void qtest_qmp_job_wait(QTestState *s, const char *job_id)
{
    QDict *response, *data, *error;
    QList *jobs;
    const QListEntry *entry;

    for (;;) {
        response = qtest_qmp_eventwait_ref(s, "JOB_STATUS_CHANGE");
        data = qdict_get_qdict(response, "data");
        if (!strcmp(qdict_get_str(data, "id"), job_id) &&
            !strcmp(qdict_get_str(data, "status"), "concluded")) {
            qobject_unref(response);
            break;
        }
        qobject_unref(response);
    }

    response = qtest_qmp(s, "{ 'execute': 'query-jobs' }");
    g_assert(qdict_haskey(response, "return"));
    jobs = qobject_to(QList, qdict_get(response, "return"));
    g_assert(jobs);
    QLIST_FOREACH_ENTRY(jobs, entry) {
        QDict *job = qobject_to(QDict, qlist_entry_obj(entry));
        if (!strcmp(qdict_get_str(job, "id"), job_id)) {
            g_assert_null(qdict_get_try_str(job, "error"));
            break;
        }
    }
    qobject_unref(response);

    response = qtest_qmp(s,
        "{ 'execute': 'job-dismiss', 'arguments': { 'id': %s } }", job_id);
    error = qdict_get_qdict(response, "error");
    g_assert_null(error);
    qobject_unref(response);
}

#ifdef CONFIG_HMP
char *qtest_vhmp(QTestState *s, const char *fmt, va_list ap)
{
    char *cmd;
    QDict *resp;
    char *ret;

    cmd = g_strdup_vprintf(fmt, ap);
    resp = qtest_qmp(s, "{'execute': 'human-monitor-command',"
                     " 'arguments': {'command-line': %s}}",
                     cmd);
    ret = g_strdup(qdict_get_try_str(resp, "return"));
    g_assert(ret);
    qobject_unref(resp);
    g_free(cmd);
    return ret;
}

char *qtest_hmp(QTestState *s, const char *fmt, ...)
{
    va_list ap;
    char *ret;

    va_start(ap, fmt);
    ret = qtest_vhmp(s, fmt, ap);
    va_end(ap);
    return ret;
}
#endif

void qtest_qemu_io(QTestState *s, const char *device,
                   const char *fmt, ...)
{
    va_list ap;
    g_autofree char *cmd = NULL;

    va_start(ap, fmt);
    cmd = g_strdup_vprintf(fmt, ap);
    va_end(ap);

    qtest_sendf(s, "qemu-io %s %s\n", device, cmd);
    qtest_rsp(s);
}

const char *qtest_get_arch(void)
{
    /*
     * We find and cache the architecture name once, because we need to
     * allocate memory to hold it. This memory will stay around for
     * the lifetime of this test process.
     */
    static const char *arch;

    if (!arch) {
        /*
         * Find the rightmost occurrence of "-system-"; the architecture
         * name runs from there to the next whitespace.
         */
        const char *qemu = qtest_qemu_binary(NULL);
        const char *sysstr = g_strrstr(qemu, "-system-");

        if (sysstr) {
            g_auto(GStrv) tokens = g_strsplit_set(sysstr + strlen("-system-"),
                                                  " \t", 2);
            if (tokens && tokens[0]) {
                arch = g_steal_pointer(&tokens[0]);
            }
        }

        if (!arch) {
            fprintf(stderr, "Can't determine architecture from binary name.\n"
                    "QTEST_QEMU_BINARY must include *-system-<arch> where "
                    "'arch' is the target architecture "
                    "(x86_64, aarch64, etc).\n");
            exit(1);
        }
    }

    return arch;
}

static bool qtest_qom_has_concrete_type(const char *parent_typename,
                                        const char *child_typename,
                                        QList **cached_list)
{
    QList *list = cached_list ? *cached_list : NULL;
    const QListEntry *p;
    QObject *qobj;
    QString *qstr;
    QDict *devinfo;

    if (!list) {
        QDict *resp;
        QDict *args;
        QTestState *qts = qtest_init("-machine none");

        args = qdict_new();
        qdict_put_bool(args, "abstract", false);
        qdict_put_str(args, "implements", parent_typename);

        resp = qtest_qmp(qts, "{'execute': 'qom-list-types', 'arguments': %p }",
                         args);
        g_assert(qdict_haskey(resp, "return"));
        list = qdict_get_qlist(resp, "return");
        qobject_ref(list);
        qobject_unref(resp);

        qtest_quit(qts);

        if (cached_list) {
            *cached_list = list;
        }
    }

    for (p = qlist_first(list); p; p = qlist_next(p)) {
        devinfo = qobject_to(QDict, qlist_entry_obj(p));
        g_assert(devinfo);

        qobj = qdict_get(devinfo, "name");
        g_assert(qobj);
        qstr = qobject_to(QString, qobj);
        g_assert(qstr);
        if (g_str_equal(qstring_get_str(qstr), child_typename)) {
            return true;
        }
    }

    return false;
}

bool qtest_has_accel(const char *accel_name)
{
    static QList *list;
    g_autofree char *accel_type = NULL;

    if (g_str_equal(accel_name, "kvm")) {
#ifdef CONFIG_KVM_TARGETS
        int i;
        const char *arch = qtest_get_arch();
        const char *targets[] = { CONFIG_KVM_TARGETS };

        for (i = 0; i < ARRAY_SIZE(targets); i++) {
            if (!strncmp(targets[i], arch, strlen(arch))) {
                if (!access("/dev/kvm", R_OK | W_OK)) {
                    return true;
                }
            }
        }
#endif
        return false;
    }

    accel_type = g_strconcat(accel_name, ACCEL_CLASS_SUFFIX, NULL);

    return qtest_qom_has_concrete_type("accel", accel_type, &list);
}

bool qtest_get_irq(QTestState *s, int num)
{
    /* dummy operation in order to make sure irq is up to date */
    qtest_inb(s, 0);

    if (s->irq_level->len <= num) {
        return false;
    }
    return g_array_index(s->irq_level, bool, num);
}

void qtest_module_load(QTestState *s, const char *prefix, const char *libname)
{
    qtest_sendf(s, "module_load %s %s\n", prefix, libname);
    qtest_rsp(s);
}

void qtest_qom_tests(QTestState *s)
{
    qtest_sendf(s, "qom-tests\n");
    qtest_rsp(s);
}

static int64_t qtest_clock_rsp(QTestState *s)
{
    gchar **words;
    int64_t clock;
    words = qtest_rsp_args(s, 2);
    clock = g_ascii_strtoll(words[1], NULL, 0);
    g_strfreev(words);
    return clock;
}

int64_t qtest_clock_step_next(QTestState *s)
{
    qtest_sendf(s, "clock_step\n");
    return qtest_clock_rsp(s);
}

int64_t qtest_clock_step(QTestState *s, int64_t step)
{
    qtest_sendf(s, "clock_step %"PRIi64"\n", step);
    return qtest_clock_rsp(s);
}

int64_t qtest_clock_set(QTestState *s, int64_t val)
{
    qtest_sendf(s, "clock_set %"PRIi64"\n", val);
    return qtest_clock_rsp(s);
}

void qtest_irq_intercept_out(QTestState *s, const char *qom_path)
{
    qtest_sendf(s, "irq_intercept_out %s\n", qom_path);
    qtest_rsp(s);
}

void qtest_irq_intercept_out_named(QTestState *s, const char *qom_path, const char *name)
{
    qtest_sendf(s, "irq_intercept_out %s %s\n", qom_path, name);
    qtest_rsp(s);
}

void qtest_irq_intercept_in(QTestState *s, const char *qom_path)
{
    qtest_sendf(s, "irq_intercept_in %s\n", qom_path);
    qtest_rsp(s);
}

void qtest_set_irq_in(QTestState *s, const char *qom_path, const char *name,
                      int num, int level)
{
    if (!name) {
        name = "unnamed-gpio-in";
    }
    qtest_sendf(s, "set_irq_in %s %s %d %d\n", qom_path, name, num, level);
    qtest_rsp(s);
}

static void qtest_out(QTestState *s, const char *cmd, uint16_t addr, uint32_t value)
{
    qtest_sendf(s, "%s 0x%x 0x%x\n", cmd, addr, value);
    qtest_rsp(s);
}

void qtest_outb(QTestState *s, uint16_t addr, uint8_t value)
{
    qtest_out(s, "outb", addr, value);
}

void qtest_outw(QTestState *s, uint16_t addr, uint16_t value)
{
    qtest_out(s, "outw", addr, qtest_big_endian(s) ? bswap16(value) : value);
}

void qtest_outl(QTestState *s, uint16_t addr, uint32_t value)
{
    qtest_out(s, "outl", addr, qtest_big_endian(s) ? bswap32(value) : value);
}

static uint32_t qtest_in(QTestState *s, const char *cmd, uint16_t addr)
{
    gchar **args;
    int ret;
    unsigned long value;

    qtest_sendf(s, "%s 0x%x\n", cmd, addr);
    args = qtest_rsp_args(s, 2);
    ret = qemu_strtoul(args[1], NULL, 0, &value);
    g_assert(!ret && value <= UINT32_MAX);
    g_strfreev(args);

    return value;
}

uint8_t qtest_inb(QTestState *s, uint16_t addr)
{
    return qtest_in(s, "inb", addr);
}

uint16_t qtest_inw(QTestState *s, uint16_t addr)
{
    uint16_t v = qtest_in(s, "inw", addr);

    return qtest_big_endian(s) ? bswap16(v) : v;
}

uint32_t qtest_inl(QTestState *s, uint16_t addr)
{
    uint32_t v = qtest_in(s, "inl", addr);

    return qtest_big_endian(s) ? bswap32(v) : v;
}

void qtest_writeb(QTestState *s, uint64_t addr, uint8_t value)
{
    qtest_writeb_attrs(s, addr, value, NULL);
}

void qtest_writew(QTestState *s, uint64_t addr, uint16_t value)
{
    qtest_writew_attrs(s, addr, value, NULL);
}

void qtest_writel(QTestState *s, uint64_t addr, uint32_t value)
{
    qtest_writel_attrs(s, addr, value, NULL);
}

void qtest_writeq(QTestState *s, uint64_t addr, uint64_t value)
{
    qtest_writeq_attrs(s, addr, value, NULL);
}

uint8_t qtest_readb(QTestState *s, uint64_t addr)
{
    return qtest_readb_attrs(s, addr, NULL);
}

uint16_t qtest_readw(QTestState *s, uint64_t addr)
{
    return qtest_readw_attrs(s, addr, NULL);
}

uint32_t qtest_readl(QTestState *s, uint64_t addr)
{
    return qtest_readl_attrs(s, addr, NULL);
}

uint64_t qtest_readq(QTestState *s, uint64_t addr)
{
    return qtest_readq_attrs(s, addr, NULL);
}

static int hex2nib(char ch)
{
    if (ch >= '0' && ch <= '9') {
        return ch - '0';
    } else if (ch >= 'a' && ch <= 'f') {
        return 10 + (ch - 'a');
    } else if (ch >= 'A' && ch <= 'F') {
        return 10 + (ch - 'a');
    } else {
        return -1;
    }
}

void qtest_memread(QTestState *s, uint64_t addr, void *data, size_t size)
{
    qtest_memread_attrs(s, addr, data, size, NULL);
}

uint64_t qtest_rtas_call(QTestState *s, const char *name,
                         uint32_t nargs, uint64_t args,
                         uint32_t nret, uint64_t ret)
{
    qtest_sendf(s, "rtas %s %u 0x%"PRIx64" %u 0x%"PRIx64"\n",
                name, nargs, args, nret, ret);
    qtest_rsp(s);
    return 0;
}

static void qtest_rsp_csr(QTestState *s, uint64_t *val)
{
    gchar **args;
    uint64_t ret;
    int rc;

    args = qtest_rsp_args(s, 3);

    rc = qemu_strtou64(args[1], NULL, 16, &ret);
    g_assert(rc == 0);
    rc = qemu_strtou64(args[2], NULL, 16, val);
    g_assert(rc == 0);

    g_strfreev(args);
}

uint64_t qtest_csr_call(QTestState *s, const char *name,
                         uint64_t cpu, int csr,
                         uint64_t *val)
{
    qtest_sendf(s, "csr %s 0x%"PRIx64" %d 0x%"PRIx64"\n",
                    name, cpu, csr, *val);

    qtest_rsp_csr(s, val);
    return 0;
}

void qtest_add_func(const char *str, void (*fn)(void))
{
    gchar *path = g_strdup_printf("/%s/%s", qtest_get_arch(), str);
    g_test_add_func(path, fn);
    g_free(path);
}

void qtest_add_data_func_full(const char *str, void *data,
                              void (*fn)(const void *),
                              GDestroyNotify data_free_func)
{
    gchar *path = g_strdup_printf("/%s/%s", qtest_get_arch(), str);
    g_test_add_data_func_full(path, data, fn, data_free_func);
    g_free(path);
}

void qtest_add_data_func(const char *str, const void *data,
                         void (*fn)(const void *))
{
    gchar *path = g_strdup_printf("/%s/%s", qtest_get_arch(), str);
    g_test_add_data_func(path, data, fn);
    g_free(path);
}

void qtest_bufwrite(QTestState *s, uint64_t addr, const void *data, size_t size)
{
    qtest_bufwrite_attrs(s, addr, data, size, NULL);
}

void qtest_bufread(QTestState *s, uint64_t addr, void *data, size_t size)
{
    qtest_bufread_attrs(s, addr, data, size, NULL);
}

void qtest_memwrite(QTestState *s, uint64_t addr, const void *data, size_t size)
{
    qtest_memwrite_attrs(s, addr, data, size, NULL);
}

void qtest_memset(QTestState *s, uint64_t addr, uint8_t pattern, size_t size)
{
    qtest_memset_attrs(s, addr, pattern, size, NULL);
}

static bool qtest_has_attrs(const char *attrs)
{
    return attrs && attrs[0];
}

void qtest_bufwrite_attrs(QTestState *s, uint64_t addr, const void *data,
                          size_t size, const char *attrs)
{
    gchar *bdata;

    bdata = g_base64_encode(data, size);
    qtest_sendf(s, "b64write 0x%" PRIx64 " 0x%zx ", addr, size);
    s->ops.send(s, bdata);
    if (qtest_has_attrs(attrs)) {
        s->ops.send(s, " ");
        s->ops.send(s, attrs);
    }
    s->ops.send(s, "\n");
    qtest_rsp(s);
    g_free(bdata);
}

void qtest_bufwrite_attrs_assert_failure(QTestState *s, uint64_t addr,
                                         const void *data, size_t size,
                                         const char *attrs)
{
    gchar *bdata;

    bdata = g_base64_encode(data, size);
    qtest_sendf(s, "b64write 0x%" PRIx64 " 0x%zx ", addr, size);
    s->ops.send(s, bdata);
    if (qtest_has_attrs(attrs)) {
        s->ops.send(s, " ");
        s->ops.send(s, attrs);
    }
    s->ops.send(s, "\n");
    qtest_rsp_assert_failure(s);
    g_free(bdata);
}

void qtest_bufread_attrs(QTestState *s, uint64_t addr, void *data, size_t size,
                         const char *attrs)
{
    gchar **args;
    size_t len;

    if (qtest_has_attrs(attrs)) {
        qtest_sendf(s, "b64read 0x%" PRIx64 " 0x%zx %s\n", addr, size, attrs);
    } else {
        qtest_sendf(s, "b64read 0x%" PRIx64 " 0x%zx\n", addr, size);
    }
    args = qtest_rsp_args(s, 2);

    g_base64_decode_inplace(args[1], &len);
    if (size != len) {
        fprintf(stderr, "bufread: asked for %zu bytes but decoded %zu\n",
                size, len);
        len = MIN(len, size);
    }

    memcpy(data, args[1], len);
    g_strfreev(args);
}

void qtest_bufread_attrs_assert_failure(QTestState *s, uint64_t addr,
                                        size_t size, const char *attrs)
{
    if (qtest_has_attrs(attrs)) {
        qtest_sendf(s, "b64read 0x%" PRIx64 " 0x%zx %s\n",
                    addr, size, attrs);
    } else {
        qtest_sendf(s, "b64read 0x%" PRIx64 " 0x%zx\n", addr, size);
    }
    qtest_rsp_assert_failure(s);
}

static void qtest_write_attrs(QTestState *s, const char *cmd,
                              uint64_t addr, uint64_t value,
                              const char *attrs)
{
    if (qtest_has_attrs(attrs)) {
        qtest_sendf(s, "%s 0x%" PRIx64 " 0x%" PRIx64 " %s\n",
                    cmd, addr, value, attrs);
    } else {
        qtest_sendf(s, "%s 0x%" PRIx64 " 0x%" PRIx64 "\n", cmd, addr, value);
    }
    qtest_rsp(s);
}

static void qtest_write_attrs_assert_failure(QTestState *s, const char *cmd,
                                              uint64_t addr, uint64_t value,
                                              const char *attrs)
{
    if (qtest_has_attrs(attrs)) {
        qtest_sendf(s, "%s 0x%" PRIx64 " 0x%" PRIx64 " %s\n",
                    cmd, addr, value, attrs);
    } else {
        qtest_sendf(s, "%s 0x%" PRIx64 " 0x%" PRIx64 "\n",
                    cmd, addr, value);
    }
    qtest_rsp_assert_failure(s);
}

static uint64_t qtest_read_attrs(QTestState *s, const char *cmd,
                                 uint64_t addr, const char *attrs)
{
    gchar **args;
    int ret;
    uint64_t value;

    if (qtest_has_attrs(attrs)) {
        qtest_sendf(s, "%s 0x%" PRIx64 " %s\n", cmd, addr, attrs);
    } else {
        qtest_sendf(s, "%s 0x%" PRIx64 "\n", cmd, addr);
    }
    args = qtest_rsp_args(s, 2);
    ret = qemu_strtou64(args[1], NULL, 0, &value);
    g_assert(!ret);
    g_strfreev(args);

    return value;
}

static void qtest_read_attrs_assert_failure(QTestState *s, const char *cmd,
                                             uint64_t addr, const char *attrs)
{
    if (qtest_has_attrs(attrs)) {
        qtest_sendf(s, "%s 0x%" PRIx64 " %s\n", cmd, addr, attrs);
    } else {
        qtest_sendf(s, "%s 0x%" PRIx64 "\n", cmd, addr);
    }
    qtest_rsp_assert_failure(s);
}

void qtest_writeb_attrs(QTestState *s, uint64_t addr, uint8_t value,
                        const char *attrs)
{
    qtest_write_attrs(s, "writeb", addr, value, attrs);
}

void qtest_writeb_attrs_assert_failure(QTestState *s, uint64_t addr,
                                       uint8_t value, const char *attrs)
{
    qtest_write_attrs_assert_failure(s, "writeb", addr, value, attrs);
}

void qtest_writew_attrs(QTestState *s, uint64_t addr, uint16_t value,
                        const char *attrs)
{
    qtest_write_attrs(s, "writew", addr, value, attrs);
}

void qtest_writel_attrs(QTestState *s, uint64_t addr, uint32_t value,
                        const char *attrs)
{
    qtest_write_attrs(s, "writel", addr, value, attrs);
}

void qtest_writeq_attrs(QTestState *s, uint64_t addr, uint64_t value,
                        const char *attrs)
{
    qtest_write_attrs(s, "writeq", addr, value, attrs);
}

uint8_t qtest_readb_attrs(QTestState *s, uint64_t addr, const char *attrs)
{
    return qtest_read_attrs(s, "readb", addr, attrs);
}

void qtest_readb_attrs_assert_failure(QTestState *s, uint64_t addr,
                                      const char *attrs)
{
    qtest_read_attrs_assert_failure(s, "readb", addr, attrs);
}

uint16_t qtest_readw_attrs(QTestState *s, uint64_t addr, const char *attrs)
{
    return qtest_read_attrs(s, "readw", addr, attrs);
}

uint32_t qtest_readl_attrs(QTestState *s, uint64_t addr, const char *attrs)
{
    return qtest_read_attrs(s, "readl", addr, attrs);
}

uint64_t qtest_readq_attrs(QTestState *s, uint64_t addr, const char *attrs)
{
    return qtest_read_attrs(s, "readq", addr, attrs);
}

void qtest_memread_attrs(QTestState *s, uint64_t addr, void *data,
                         size_t size, const char *attrs)
{
    uint8_t *ptr = data;
    gchar **args;
    size_t i;

    if (!size) {
        return;
    }

    if (qtest_has_attrs(attrs)) {
        qtest_sendf(s, "read 0x%" PRIx64 " 0x%zx %s\n", addr, size, attrs);
    } else {
        qtest_sendf(s, "read 0x%" PRIx64 " 0x%zx\n", addr, size);
    }
    args = qtest_rsp_args(s, 2);

    for (i = 0; i < size; i++) {
        ptr[i] = hex2nib(args[1][2 + (i * 2)]) << 4;
        ptr[i] |= hex2nib(args[1][2 + (i * 2) + 1]);
    }

    g_strfreev(args);
}

void qtest_memread_attrs_assert_failure(QTestState *s, uint64_t addr,
                                        size_t size, const char *attrs)
{
    if (qtest_has_attrs(attrs)) {
        qtest_sendf(s, "read 0x%" PRIx64 " 0x%zx %s\n", addr, size, attrs);
    } else {
        qtest_sendf(s, "read 0x%" PRIx64 " 0x%zx\n", addr, size);
    }
    qtest_rsp_assert_failure(s);
}

void qtest_memwrite_attrs(QTestState *s, uint64_t addr, const void *data,
                          size_t size, const char *attrs)
{
    const uint8_t *ptr = data;
    size_t i;
    char *enc;

    if (!size) {
        return;
    }

    enc = g_malloc(2 * size + 1);

    for (i = 0; i < size; i++) {
        sprintf(&enc[i * 2], "%02x", ptr[i]);
    }

    if (qtest_has_attrs(attrs)) {
        qtest_sendf(s, "write 0x%" PRIx64 " 0x%zx 0x%s %s\n",
                    addr, size, enc, attrs);
    } else {
        qtest_sendf(s, "write 0x%" PRIx64 " 0x%zx 0x%s\n", addr, size, enc);
    }
    qtest_rsp(s);
    g_free(enc);
}

void qtest_memwrite_attrs_assert_failure(QTestState *s, uint64_t addr,
                                         const void *data, size_t size,
                                         const char *attrs)
{
    const uint8_t *ptr = data;
    size_t i;
    char *enc;

    g_assert(size);
    enc = g_malloc(2 * size + 1);

    for (i = 0; i < size; i++) {
        sprintf(&enc[i * 2], "%02x", ptr[i]);
    }

    if (qtest_has_attrs(attrs)) {
        qtest_sendf(s, "write 0x%" PRIx64 " 0x%zx 0x%s %s\n",
                    addr, size, enc, attrs);
    } else {
        qtest_sendf(s, "write 0x%" PRIx64 " 0x%zx 0x%s\n", addr, size, enc);
    }
    qtest_rsp_assert_failure(s);
    g_free(enc);
}

void qtest_memset_attrs(QTestState *s, uint64_t addr, uint8_t pattern,
                        size_t size, const char *attrs)
{
    if (qtest_has_attrs(attrs)) {
        qtest_sendf(s, "memset 0x%" PRIx64 " 0x%zx 0x%02x %s\n",
                    addr, size, pattern, attrs);
    } else {
        qtest_sendf(s, "memset 0x%" PRIx64 " 0x%zx 0x%02x\n",
                    addr, size, pattern);
    }
    qtest_rsp(s);
}

void qtest_memset_attrs_assert_failure(QTestState *s, uint64_t addr,
                                       uint8_t pattern, size_t size,
                                       const char *attrs)
{
    if (qtest_has_attrs(attrs)) {
        qtest_sendf(s, "memset 0x%" PRIx64 " 0x%zx 0x%02x %s\n",
                    addr, size, pattern, attrs);
    } else {
        qtest_sendf(s, "memset 0x%" PRIx64 " 0x%zx 0x%02x\n",
                    addr, size, pattern);
    }
    qtest_rsp_assert_failure(s);
}

QDict *qtest_vqmp_assert_failure_ref(QTestState *qts,
                                     const char *fmt, va_list args)
{
    QDict *response;
    QDict *ret;

    response = qtest_vqmp(qts, fmt, args);

    g_assert(response);
    if (!qdict_haskey(response, "error")) {
        g_autoptr(GString) s = qobject_to_json_pretty(QOBJECT(response), true);
        g_test_message("%s", s->str);
    }
    g_assert(qdict_haskey(response, "error"));
    g_assert(!qdict_haskey(response, "return"));
    ret = qdict_get_qdict(response, "error");
    qobject_ref(ret);
    qobject_unref(response);

    return ret;
}

QDict *qtest_vqmp_assert_success_ref(QTestState *qts,
                                     const char *fmt, va_list args)
{
    QDict *response;
    QDict *ret;

    response = qtest_vqmp(qts, fmt, args);

    g_assert(response);
    if (!qdict_haskey(response, "return")) {
        g_autoptr(GString) s = qobject_to_json_pretty(QOBJECT(response), true);
        g_test_message("%s", s->str);
    }
    g_assert(qdict_haskey(response, "return"));
    ret = qdict_get_qdict(response, "return");
    qobject_ref(ret);
    qobject_unref(response);

    return ret;
}

void qtest_vqmp_assert_success(QTestState *qts,
                               const char *fmt, va_list args)
{
    QDict *response;

    response = qtest_vqmp_assert_success_ref(qts, fmt, args);

    qobject_unref(response);
}

#ifndef _WIN32
QDict *qtest_vqmp_fds_assert_success_ref(QTestState *qts, int *fds, size_t nfds,
                                         const char *fmt, va_list args)
{
    QDict *response;
    QDict *ret;

    response = qtest_vqmp_fds(qts, fds, nfds, fmt, args);

    g_assert(response);
    if (!qdict_haskey(response, "return")) {
        g_autoptr(GString) s = qobject_to_json_pretty(QOBJECT(response), true);
        g_test_message("%s", s->str);
    }
    g_assert(qdict_haskey(response, "return"));
    ret = qdict_get_qdict(response, "return");
    qobject_ref(ret);
    qobject_unref(response);

    return ret;
}

void qtest_vqmp_fds_assert_success(QTestState *qts, int *fds, size_t nfds,
                                   const char *fmt, va_list args)
{
    QDict *response;
    response = qtest_vqmp_fds_assert_success_ref(qts, fds, nfds, fmt, args);
    qobject_unref(response);
}
#endif /* !_WIN32 */

QDict *qtest_qmp_assert_failure_ref(QTestState *qts, const char *fmt, ...)
{
    QDict *response;
    va_list ap;

    va_start(ap, fmt);
    response = qtest_vqmp_assert_failure_ref(qts, fmt, ap);
    va_end(ap);
    return response;
}

QDict *qtest_qmp_assert_success_ref(QTestState *qts, const char *fmt, ...)
{
    QDict *response;
    va_list ap;
    va_start(ap, fmt);
    response = qtest_vqmp_assert_success_ref(qts, fmt, ap);
    va_end(ap);
    return response;
}

void qtest_qmp_assert_success(QTestState *qts, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    qtest_vqmp_assert_success(qts, fmt, ap);
    va_end(ap);
}

#ifndef _WIN32
QDict *qtest_qmp_fds_assert_success_ref(QTestState *qts, int *fds, size_t nfds,
                                        const char *fmt, ...)
{
    QDict *response;
    va_list ap;
    va_start(ap, fmt);
    response = qtest_vqmp_fds_assert_success_ref(qts, fds, nfds, fmt, ap);
    va_end(ap);
    return response;
}

void qtest_qmp_fds_assert_success(QTestState *qts, int *fds, size_t nfds,
                                  const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    qtest_vqmp_fds_assert_success(qts, fds, nfds, fmt, ap);
    va_end(ap);
}
#endif /* !_WIN32 */

bool qtest_big_endian(QTestState *s)
{
    return s->big_endian;
}

static bool qtest_check_machine_version(const char *mname, const char *basename,
                                        int major, int minor)
{
    char *newname;
    bool is_equal;

    newname = g_strdup_printf("%s-%i.%i", basename, major, minor);
    is_equal = g_str_equal(mname, newname);
    g_free(newname);

    return is_equal;
}

static bool qtest_is_old_versioned_machine(const char *mname)
{
    const char *dash = strrchr(mname, '-');
    const char *dot = strrchr(mname, '.');
    const char *chr;
    char *bname;
    const int major = QEMU_VERSION_MAJOR;
    const int minor = QEMU_VERSION_MINOR;
    bool res = false;

    if (dash && dot && dot > dash) {
        for (chr = dash + 1; *chr; chr++) {
            if (!qemu_isdigit(*chr) && *chr != '.') {
                return false;
            }
        }
        /*
         * Now check if it is one of the latest versions. Check major + 1
         * and minor + 1 versions as well, since they might already exist
         * in the development branch.
         */
        bname = g_strdup(mname);
        bname[dash - mname] = 0;
        res = !qtest_check_machine_version(mname, bname, major + 1, 0) &&
              !qtest_check_machine_version(mname, bname, major, minor + 1) &&
              !qtest_check_machine_version(mname, bname, major, minor);
        g_free(bname);
    }

    return res;
}

struct MachInfo {
    char *name;
    char *alias;
};

struct CpuModel {
    char *name;
    char *alias_of;
    bool deprecated;
};

static void qtest_free_machine_list(struct MachInfo *machines)
{
    if (machines) {
        for (int i = 0; machines[i].name != NULL; i++) {
            g_free(machines[i].name);
            g_free(machines[i].alias);
        }

        g_free(machines);
    }
}

/*
 * Returns an array with pointers to the available machine names.
 * The terminating entry has the name set to NULL.
 */
static struct MachInfo *qtest_get_machines(const char *var)
{
    static struct MachInfo *machines;
    static char *qemu_bin;
    const char *new_qemu_bin;
    QDict *response, *minfo;
    QList *list;
    const QListEntry *p;
    QObject *qobj;
    QString *qstr;
    QTestState *qts;
    int idx;

    new_qemu_bin = qtest_qemu_binary(var);
    if (g_strcmp0(qemu_bin, new_qemu_bin)) {
        g_free(qemu_bin);
        qemu_bin = g_strdup(new_qemu_bin);

        /* new qemu, clear the cache */
        qtest_free_machine_list(machines);
        machines = NULL;
    }

    if (machines) {
        return machines;
    }

    silence_spawn_log = !g_test_verbose();

    qts = qtest_init_ext(var, "-machine none", NULL, true);
    response = qtest_qmp(qts, "{ 'execute': 'query-machines' }");
    g_assert(response);
    list = qdict_get_qlist(response, "return");
    g_assert(list);

    machines = g_new(struct MachInfo, qlist_size(list) + 1);

    for (p = qlist_first(list), idx = 0; p; p = qlist_next(p), idx++) {
        minfo = qobject_to(QDict, qlist_entry_obj(p));
        g_assert(minfo);

        qobj = qdict_get(minfo, "name");
        g_assert(qobj);
        qstr = qobject_to(QString, qobj);
        g_assert(qstr);
        machines[idx].name = g_strdup(qstring_get_str(qstr));

        qobj = qdict_get(minfo, "alias");
        if (qobj) {                               /* The alias is optional */
            qstr = qobject_to(QString, qobj);
            g_assert(qstr);
            machines[idx].alias = g_strdup(qstring_get_str(qstr));
        } else {
            machines[idx].alias = NULL;
        }
    }

    qtest_quit(qts);
    qobject_unref(response);

    silence_spawn_log = false;

    memset(&machines[idx], 0, sizeof(struct MachInfo)); /* Terminating entry */
    return machines;
}

static struct CpuModel *qtest_get_cpu_models(void)
{
    static struct CpuModel *cpus;
    QDict *response, *minfo;
    QList *list;
    const QListEntry *p;
    QObject *qobj;
    QString *qstr;
    QBool *qbool;
    QTestState *qts;
    int idx;

    if (cpus) {
        return cpus;
    }

    silence_spawn_log = !g_test_verbose();

    qts = qtest_init_ext(NULL, "-machine none", NULL, true);
    response = qtest_qmp(qts, "{ 'execute': 'query-cpu-definitions' }");
    g_assert(response);
    list = qdict_get_qlist(response, "return");
    g_assert(list);

    cpus = g_new0(struct CpuModel, qlist_size(list) + 1);

    for (p = qlist_first(list), idx = 0; p; p = qlist_next(p), idx++) {
        minfo = qobject_to(QDict, qlist_entry_obj(p));
        g_assert(minfo);

        qobj = qdict_get(minfo, "name");
        g_assert(qobj);
        qstr = qobject_to(QString, qobj);
        g_assert(qstr);
        cpus[idx].name = g_strdup(qstring_get_str(qstr));

        qobj = qdict_get(minfo, "alias_of");
        if (qobj) { /* old machines do not report aliases */
            qstr = qobject_to(QString, qobj);
            g_assert(qstr);
            cpus[idx].alias_of = g_strdup(qstring_get_str(qstr));
        } else {
            cpus[idx].alias_of = NULL;
        }

        qobj = qdict_get(minfo, "deprecated");
        qbool = qobject_to(QBool, qobj);
        g_assert(qbool);
        cpus[idx].deprecated = qbool_get_bool(qbool);
    }

    qtest_quit(qts);
    qobject_unref(response);

    silence_spawn_log = false;

    return cpus;
}

bool qtest_has_cpu_model(const char *cpu)
{
    struct CpuModel *cpus;
    int i;

    cpus = qtest_get_cpu_models();

    for (i = 0; cpus[i].name != NULL; i++) {
        if (g_str_equal(cpu, cpus[i].name) ||
            (cpus[i].alias_of && g_str_equal(cpu, cpus[i].alias_of))) {
            return true;
        }
    }

    return false;
}

void qtest_cb_for_every_machine(void (*cb)(const char *machine),
                                bool skip_old_versioned)
{
    struct MachInfo *machines;
    int i;

    machines = qtest_get_machines(NULL);

    for (i = 0; machines[i].name != NULL; i++) {
        /* Ignore machines that cannot be used for qtests */
        if (!strncmp("xenfv", machines[i].name, 5) ||
            g_str_equal("xenpv", machines[i].name) ||
            g_str_equal("xenpvh", machines[i].name) ||
            g_str_equal("vmapple", machines[i].name) ||
            g_str_equal("nitro", machines[i].name) ||
            g_str_equal("nitro-enclave", machines[i].name)) {
            continue;
        }
        if (!skip_old_versioned ||
            !qtest_is_old_versioned_machine(machines[i].name)) {
            cb(machines[i].name);
        }
    }
}

char *qtest_resolve_machine_alias(const char *var, const char *alias)
{
    struct MachInfo *machines;
    int i;

    machines = qtest_get_machines(var);

    for (i = 0; machines[i].name != NULL; i++) {
        if (machines[i].alias && g_str_equal(alias, machines[i].alias)) {
            return g_strdup(machines[i].name);
        }
    }

    return NULL;
}

bool qtest_has_machine_with_env(const char *var, const char *machine)
{
    struct MachInfo *machines;
    int i;

    machines = qtest_get_machines(var);

    for (i = 0; machines[i].name != NULL; i++) {
        if (g_str_equal(machine, machines[i].name) ||
            (machines[i].alias && g_str_equal(machine, machines[i].alias))) {
            return true;
        }
    }

    return false;
}

bool qtest_has_machine(const char *machine)
{
    return qtest_has_machine_with_env(NULL, machine);
}

bool qtest_has_device(const char *device)
{
    static QList *list;

    return qtest_qom_has_concrete_type("device", device, &list);
}

/*
 * Generic hot-plugging test via the device_add QMP commands.
 */
void qtest_qmp_device_add_qdict(QTestState *qts, const char *drv,
                                const QDict *arguments)
{
    QDict *resp;
    QDict *args = arguments ? qdict_clone_shallow(arguments) : qdict_new();

    g_assert(!qdict_haskey(args, "driver"));
    qdict_put_str(args, "driver", drv);
    resp = qtest_qmp(qts, "{'execute': 'device_add', 'arguments': %p}", args);
    g_assert(resp);
    g_assert(!qdict_haskey(resp, "event")); /* We don't expect any events */
    if (qdict_haskey(resp, "error")) {
        fprintf(stderr, "error: %s\n",
            qdict_get_str(qdict_get_qdict(resp, "error"), "desc"));
    }
    g_assert(!qdict_haskey(resp, "error"));
    qobject_unref(resp);
}

void qtest_qmp_device_add(QTestState *qts, const char *driver, const char *id,
                          const char *fmt, ...)
{
    QDict *args;
    va_list ap;

    va_start(ap, fmt);
    args = qdict_from_vjsonf_nofail(fmt, ap);
    va_end(ap);

    g_assert(!qdict_haskey(args, "id"));
    qdict_put_str(args, "id", id);

    qtest_qmp_device_add_qdict(qts, driver, args);
    qobject_unref(args);
}

void qtest_qmp_add_client(QTestState *qts, const char *protocol, int fd)
{
    QDict *resp;

#ifdef WIN32
    WSAPROTOCOL_INFOW info;
    g_autofree char *info64  = NULL;
    SOCKET s;

    assert(fd_is_socket(fd));
    s = _get_osfhandle(fd);
    if (WSADuplicateSocketW(s, GetProcessId((HANDLE)qts->qemu_pid), &info) == SOCKET_ERROR) {
        g_autofree char *emsg = g_win32_error_message(WSAGetLastError());
        g_error("WSADuplicateSocketW failed: %s", emsg);
    }
    info64 = g_base64_encode((guchar *)&info, sizeof(info));
    resp = qtest_qmp(qts, "{'execute': 'get-win32-socket',"
                     "'arguments': {'fdname': 'fdname', 'info': %s}}", info64);
#else
    resp = qtest_qmp_fds(qts, &fd, 1, "{'execute': 'getfd',"
                         "'arguments': {'fdname': 'fdname'}}");
#endif
    g_assert(resp);
    g_assert(!qdict_haskey(resp, "event")); /* We don't expect any events */
    g_assert(!qdict_haskey(resp, "error"));
    qobject_unref(resp);

    resp = qtest_qmp(
        qts, "{'execute': 'add_client',"
        "'arguments': {'protocol': %s, 'fdname': 'fdname'}}", protocol);
    g_assert(resp);
    g_assert(!qdict_haskey(resp, "event")); /* We don't expect any events */
    g_assert(!qdict_haskey(resp, "error"));
    qobject_unref(resp);
}

/*
 * Generic hot-unplugging test via the device_del QMP command.
 * Device deletion will get one response and one event. For example:
 *
 * {'execute': 'device_del','arguments': { 'id': 'scsi-hd'}}
 *
 * will get this one:
 *
 * {"timestamp": {"seconds": 1505289667, "microseconds": 569862},
 *  "event": "DEVICE_DELETED", "data": {"device": "scsi-hd",
 *  "path": "/machine/peripheral/scsi-hd"}}
 *
 * and this one:
 *
 * {"return": {}}
 */
void qtest_qmp_device_del_send(QTestState *qts, const char *id)
{
    QDict *rsp = qtest_qmp(qts, "{'execute': 'device_del', "
                                "'arguments': {'id': %s}}", id);
    g_assert(rsp);
    g_assert(qdict_haskey(rsp, "return"));
    g_assert(!qdict_haskey(rsp, "error"));
    qobject_unref(rsp);
}

void qtest_qmp_device_del(QTestState *qts, const char *id)
{
    qtest_qmp_device_del_send(qts, id);
    qtest_qmp_eventwait(qts, "DEVICE_DELETED");
}

static void qtest_client_set_tx_handler(QTestState *s,
                    QTestSendFn send)
{
    s->ops.send = send;
}
static void qtest_client_set_rx_handler(QTestState *s, QTestRecvFn recv)
{
    s->ops.recv_line = recv;
}
/* A type-safe wrapper for s->send() */
static void send_wrapper(QTestState *s, const char *buf)
{
    s->ops.external_send(s, buf);
}

static GString *qtest_client_inproc_recv_line(QTestState *s)
{
    GString *line;
    size_t offset;
    char *eol;

    eol = strchr(s->rx->str, '\n');
    offset = eol - s->rx->str;
    line = g_string_new_len(s->rx->str, offset);
    g_string_erase(s->rx, 0, offset + 1);
    return line;
}

QTestState *qtest_inproc_init(QTestState **s, bool log, const char* arch,
                    void (*send)(void*, const char*))
{
    QTestState *qts;
    qts = g_new0(QTestState, 1);
    qts->pending_events = NULL;
    *s = qts; /* Expose qts early on, since the query endianness relies on it */
    qts->wstatus = 0;
    qts->irq_level = g_array_new(false, true, sizeof(bool));

    qtest_client_set_rx_handler(qts, qtest_client_inproc_recv_line);

    /* send() may not have a matching prototype, so use a type-safe wrapper */
    qts->ops.external_send = send;
    qtest_client_set_tx_handler(qts, send_wrapper);

    qts->big_endian = qtest_query_target_endianness(qts);

    /*
     * Set a dummy path for QTEST_QEMU_BINARY. Doesn't need to exist, but this
     * way, qtest_get_arch works for inproc qtest.
     */
    gchar *bin_path = g_strconcat("/qemu-system-", arch, NULL);
    if (!g_setenv("QTEST_QEMU_BINARY", bin_path, 0)) {
        fprintf(stderr,
                "Could not set environment variable QTEST_QEMU_BINARY\n");
        exit(1);
    }
    g_free(bin_path);

    return qts;
}

void qtest_client_inproc_recv(void *opaque, const char *str)
{
    QTestState *qts = *(QTestState **)opaque;

    if (!qts->rx) {
        qts->rx = g_string_new(NULL);
    }
    g_string_append(qts->rx, str);
}

void qtest_qom_set_bool(QTestState *s, const char *path, const char *property,
                         bool value)
{
    QDict *r;

    r = qtest_qmp(s, "{ 'execute': 'qom-set', 'arguments': "
                     "{ 'path': %s, 'property': %s, 'value': %i } }",
                     path, property, value);
    qobject_unref(r);
}

bool qtest_qom_get_bool(QTestState *s, const char *path, const char *property)
{
    QDict *r;
    bool b;

    r = qtest_qmp(s, "{ 'execute': 'qom-get', 'arguments': "
                     "{ 'path': %s, 'property': %s } }", path, property);
    b = qdict_get_bool(r, "return");
    qobject_unref(r);

    return b;
}

bool have_qemu_img(void)
{
    char *rpath;
    const char *path = getenv("QTEST_QEMU_IMG");
    if (!path) {
        return false;
    }

    rpath = realpath(path, NULL);
    if (!rpath) {
        return false;
    } else {
        free(rpath);
        return true;
    }
}

bool mkimg(const char *file, const char *fmt, unsigned size_mb)
{
    gchar *cli;
    bool ret;
    int rc;
    GError *err = NULL;
    char *qemu_img_path;
    gchar *out, *out2;
    char *qemu_img_abs_path;

    qemu_img_path = getenv("QTEST_QEMU_IMG");
    if (!qemu_img_path) {
        return false;
    }
    qemu_img_abs_path = realpath(qemu_img_path, NULL);
    if (!qemu_img_abs_path) {
        return false;
    }

    cli = g_strdup_printf("%s create -f %s %s %uM", qemu_img_abs_path,
                          fmt, file, size_mb);
    ret = g_spawn_command_line_sync(cli, &out, &out2, &rc, &err);
    if (err || !g_spawn_check_exit_status(rc, &err)) {
        fprintf(stderr, "%s\n", err->message);
        g_error_free(err);
    }

    g_free(out);
    g_free(out2);
    g_free(cli);
    free(qemu_img_abs_path);

    return ret && !err;
}

bool qtest_verbose(const char *domain)
{
    const gchar *found, *log = g_getenv("QTEST_LOG");

    assert(domain);

    if (log) {
        /*
         * verbose=true for all domains if:
         *  QTEST_LOG=
         *  QTEST_LOG=1
         *  other one-character variations
         */
        if (log[0] == '\0' || log[1] == '\0') {
            return true;
        }

        /*
         * verbose=true for specified domains if:
         *  QTEST_LOG=<domain>
         *  QTEST_LOG=<domain1>,<domain2>
         *  allows other separators, except - and +
         *
         * verbose=false for specified domains if:
         *  QTEST_LOG=-<domain>
         *  QTEST_LOG=<domain1>,-<domain2> (only false for domain2)
         *  allows other separators, except - and +
         */
        found = g_strstr_len(log, -1, domain);

        if (found) {
            /* reject options given twice */
            assert(!g_strstr_len(found + strlen(domain), -1, domain));

            if (found > log) {
                ptrdiff_t i = found - log - 1;
                if (log[i] == '-') {
                    return false;
                }
            }
            return true;
        } else {
            /*
             * If filtering out a specific domain, all others are
             * enabled.
             */
            return !!g_strstr_len(log, -1, "-");
        }
    }

    return false;
}
