/* SPDX-License-Identifier: LGPL-2.1-or-later */

#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include "sd-varlink.h"

#include "bpf-link.h"
#include "bpf-socket-ratelimit.h"
#include "bpf-util.h"
#include "cgroup.h"
#include "cgroup-util.h"
#include "fd-util.h"
#include "fdset.h"
#include "format-util.h"
#include "hashmap.h"
#include "lsm-util.h"
#include "manager.h"
#include "manager-serialize.h"
#include "mountpoint-util.h"
#include "serialize.h"
#include "service.h"
#include "socket-ratelimit-skel.h"
#include "socket-util.h"
#include "stdio-util.h"
#include "tests.h"
#include "user-util.h"
#include "varlink.h"
#include "varlink-util.h"

static uint32_t map_id(int fd) {
        struct bpf_map_info info = {};
        uint32_t size = sizeof(info);

        ASSERT_OK_ERRNO(sym_bpf_obj_get_info_by_fd(fd, &info, &size));
        return info.id;
}

static int make_receiver(struct socket_ratelimit_bpf *obj, uid_t uid, union sockaddr_union *ret_sa, socklen_t *ret_len) {
        _cleanup_close_ int fd = -EBADF;
        char name[STRLEN("@test-notify-limit--") + DECIMAL_STR_MAX(pid_t) + DECIMAL_STR_MAX(uid_t)];
        uint32_t flag = 1;
        int len;

        ASSERT_OK_ERRNO(seteuid(uid));
        fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        ASSERT_OK_ERRNO(seteuid(0));
        ASSERT_OK_ERRNO(fd);

        xsprintf(name, "@test-notify-limit-%d-" UID_FMT, getpid(), uid);
        len = ASSERT_OK(sockaddr_un_set_path(&ret_sa->un, name));
        ASSERT_OK_ERRNO(bind(fd, &ret_sa->sa, len));

        /* Mark sockets directly so the send hook can be tested on kernels without bpf_sock_read_xattr(). */
        ASSERT_OK_ERRNO(sym_bpf_map_update_elem(
                               sym_bpf_map__fd(obj->maps.socket_ratelimit_flag_map), &fd, &flag, BPF_NOEXIST));
        *ret_len = len;
        return TAKE_FD(fd);
}

static void send_message(int sender, int receiver, const union sockaddr_union *sa, socklen_t len, bool allowed) {
        char c;
        ssize_t n;

        n = sendto(sender, "x", 1, MSG_DONTWAIT, &sa->sa, len);
        if (allowed) {
                ASSERT_EQ(n, 1);
                ASSERT_EQ(recv(receiver, &c, 1, MSG_DONTWAIT), 1);
        } else {
                ASSERT_EQ(n, -1);
                ASSERT_EQ(errno, EAGAIN);
        }
}

typedef struct MapReply {
        uint32_t expected_id;
        int expected_error;
        bool received;
} MapReply;

static int map_reply(sd_varlink *link, sd_json_variant *parameters, const char *error_id, sd_varlink_reply_flags_t flags, void *userdata) {
        MapReply *reply = ASSERT_PTR(userdata);

        if (reply->expected_error != 0) {
                ASSERT_NOT_NULL(error_id);
                ASSERT_EQ(sd_varlink_error_to_errno(error_id, parameters), reply->expected_error);
        } else {
                _cleanup_close_ int fd = -EBADF;
                sd_json_variant *index;

                ASSERT_NULL(error_id);
                ASSERT_NOT_NULL(index = sd_json_variant_by_key(parameters, "mapFileDescriptor"));
                fd = ASSERT_OK(sd_varlink_take_fd(link, sd_json_variant_unsigned(index)));
                ASSERT_EQ(map_id(fd), reply->expected_id);
        }

        reply->received = true;
        return 0;
}

static void test_varlink_map(Manager *m, uid_t uid, uint32_t expected_id, int expected_error, bool supply_uid) {
        _cleanup_(sd_varlink_unrefp) sd_varlink *client = NULL;
        _cleanup_close_pair_ int pair[2] = EBADF_PAIR;
        MapReply reply = { .expected_id = expected_id, .expected_error = expected_error };

        /* SO_PEERCRED captures these credentials when the socket pair is created. */
        ASSERT_OK_ERRNO(seteuid(uid));
        ASSERT_OK_ERRNO(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, pair));
        ASSERT_OK_ERRNO(seteuid(0));
        ASSERT_OK(sd_varlink_server_add_connection(m->varlink_server, pair[0], /* ret= */ NULL));
        TAKE_FD(pair[0]);
        ASSERT_OK(sd_varlink_connect_fd(&client, pair[1]));
        TAKE_FD(pair[1]);
        ASSERT_OK(sd_varlink_set_allow_fd_passing_input(client, true));
        ASSERT_OK(sd_varlink_attach_event(client, m->event, 0));
        sd_varlink_set_userdata(client, &reply);
        ASSERT_OK(sd_varlink_bind_reply(client, map_reply));

        if (supply_uid)
                ASSERT_OK(sd_varlink_invokebo(client, "io.systemd.Manager.GetSocketRateLimitMap", SD_JSON_BUILD_PAIR_UNSIGNED("uid", 0)));
        else
                ASSERT_OK(sd_varlink_invoke(client, "io.systemd.Manager.GetSocketRateLimitMap", /* parameters= */ NULL));

        while (!reply.received)
                ASSERT_GT(sd_event_run(m->event, USEC_PER_SEC), 0);
}

int main(int argc, char *argv[]) {
        _cleanup_(bpf_link_freep) struct bpf_link *link = NULL;
        _cleanup_free_ char *cgroup = NULL, *path = NULL;
        _cleanup_close_ int root_fd = -EBADF, user_fd = -EBADF, other_fd = -EBADF, again_fd = -EBADF;
        _cleanup_close_ int root_socket = -EBADF, user_socket = -EBADF, other_socket = -EBADF, sender = -EBADF;
        _cleanup_fclose_ FILE *serialization = NULL;
        _cleanup_fdset_free_ FDSet *fds = NULL;
        Manager system = { .runtime_scope = RUNTIME_SCOPE_SYSTEM, .socket_ratelimit_map_fd = -EBADF };
        Manager user = { .runtime_scope = RUNTIME_SCOPE_USER, .socket_ratelimit_map_fd = -EBADF };
        Manager restored = { .runtime_scope = RUNTIME_SCOPE_USER, .socket_ratelimit_map_fd = -EBADF };
        CGroupRuntime crt = {};
        Service service = { .meta = { .type = UNIT_SERVICE, .manager = &system }, .cgroup_runtime = &crt };
        Service user_manager = {
                .meta = {
                        .type = UNIT_SERVICE,
                        .manager = &system,
                        .id = (char[]) { "user@65534.service" },
                        .instance = (char[]) { "65534" },
                },
                .state = SERVICE_RUNNING,
        };
        Unit root_unit = { .manager = &system, .id = (char[]) { "user@0.service" }, .instance = (char[]) { "0" } };
        union sockaddr_union root_sa, user_sa, other_sa;
        socklen_t root_len, user_len, other_len;
        uint32_t uid, id;
        int status, r;
        pid_t pid;

        test_setup_logging(LOG_DEBUG);

        if (geteuid() != 0)
                return log_tests_skipped("Requires root");
        if (lsm_supported("bpf") <= 0)
                return log_tests_skipped("BPF LSM is not available");
        ASSERT_OK(dlopen_bpf(LOG_DEBUG));

        system.socket_ratelimit = socket_ratelimit_bpf__open();
        ASSERT_NOT_NULL(system.socket_ratelimit);
        ASSERT_OK(sym_bpf_program__set_autoload(system.socket_ratelimit->progs.sd_socket_ratelimit_bind, false));
        ASSERT_OK(socket_ratelimit_bpf__load(system.socket_ratelimit));
        link = sym_bpf_program__attach_lsm(system.socket_ratelimit->progs.sd_socket_ratelimit_send);
        ASSERT_OK(bpf_get_error_translated(link));

        ASSERT_OK(cg_pid_get_path(0, &cgroup));
        ASSERT_OK(cg_get_path(cgroup, /* suffix= */ NULL, &path));
        ASSERT_OK(path_to_handle_u64(path, &crt.cgroup_id));

        root_fd = ASSERT_OK(bpf_socket_ratelimit_get_user_map(&system, 0));
        user_fd = ASSERT_OK(bpf_socket_ratelimit_get_user_map(&system, UID_NOBODY));
        other_fd = ASSERT_OK(bpf_socket_ratelimit_get_user_map(&system, UID_NOBODY - 1));
        again_fd = ASSERT_OK(bpf_socket_ratelimit_get_user_map(&system, UID_NOBODY));
        ASSERT_EQ(map_id(user_fd), map_id(again_fd));
        ASSERT_NE(map_id(root_fd), map_id(user_fd));
        ASSERT_NE(map_id(other_fd), map_id(user_fd));
        system.socket_ratelimit_map_fd = root_fd;
        user.socket_ratelimit_map_fd = user_fd;

        ASSERT_OK(sd_event_new(&system.event));
        ASSERT_OK(manager_setup_varlink_server(&system));
        ASSERT_OK(hashmap_ensure_put(&system.units, &string_hash_ops, user_manager.meta.id, UNIT(&user_manager)));
        test_varlink_map(&system, 0, map_id(root_fd), 0, false);
        test_varlink_map(&system, UID_NOBODY, map_id(user_fd), 0, false);
        test_varlink_map(&system, UID_NOBODY, 0, -EINVAL, true);
        user_manager.state = SERVICE_DEAD;
        test_varlink_map(&system, UID_NOBODY, 0, -ESRCH, false);
        user_manager.state = SERVICE_RUNNING;
        system.varlink_server = sd_varlink_server_unref(system.varlink_server);
        system.event = sd_event_unref(system.event);
        system.units = hashmap_free(system.units);

        ASSERT_OK(bpf_socket_ratelimit_install(UNIT(&service), USEC_PER_HOUR, 1));
        service.meta.manager = &user;
        ASSERT_OK(bpf_socket_ratelimit_install(UNIT(&service), USEC_PER_HOUR, 2));

        /* Map element operations on the delegated fd need no capabilities, and cannot change root's map. */
        pid = ASSERT_OK_ERRNO(fork());
        if (pid == 0) {
                ASSERT_OK_ERRNO(setresuid(UID_NOBODY, UID_NOBODY, UID_NOBODY));
                ASSERT_OK(bpf_socket_ratelimit_cleanup(UNIT(&service)));
                ASSERT_OK(bpf_socket_ratelimit_install(UNIT(&service), USEC_PER_HOUR, 2));
                _exit(EXIT_SUCCESS);
        }
        ASSERT_EQ(waitpid(pid, &status, 0), pid);
        ASSERT_TRUE(WIFEXITED(status));
        ASSERT_EQ(WEXITSTATUS(status), EXIT_SUCCESS);

        root_socket = make_receiver(system.socket_ratelimit, 0, &root_sa, &root_len);
        user_socket = make_receiver(system.socket_ratelimit, UID_NOBODY, &user_sa, &user_len);
        other_socket = make_receiver(system.socket_ratelimit, UID_NOBODY - 1, &other_sa, &other_len);
        sender = ASSERT_OK_ERRNO(socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));

        send_message(sender, root_socket, &root_sa, root_len, true);
        send_message(sender, root_socket, &root_sa, root_len, false);
        send_message(sender, user_socket, &user_sa, user_len, true);
        send_message(sender, user_socket, &user_sa, user_len, true);
        send_message(sender, user_socket, &user_sa, user_len, false);
        send_message(sender, other_socket, &other_sa, other_len, true);
        send_message(sender, other_socket, &other_sa, other_len, true);

        /* Restoring a user manager must keep the same map and the exhausted budget. */
        ASSERT_NOT_NULL(fds = fdset_new());
        ASSERT_OK(open_serialization_file("test-notify-limit", &serialization));
        ASSERT_OK(bpf_socket_ratelimit_serialize(&user, serialization, fds));
        rewind(serialization);
        ASSERT_OK(manager_deserialize(&restored, serialization, fds));
        ASSERT_EQ(map_id(restored.socket_ratelimit_map_fd), map_id(user_fd));
        ASSERT_OK(bpf_socket_ratelimit_setup(&restored));
        send_message(sender, user_socket, &user_sa, user_len, false);
        restored.socket_ratelimit_map_fd = safe_close(restored.socket_ratelimit_map_fd);

        /* Reinstalling an existing entry must not reset its budget. Cleanup only affects this manager. */
        ASSERT_OK(bpf_socket_ratelimit_install(UNIT(&service), USEC_PER_HOUR, 2));
        send_message(sender, user_socket, &user_sa, user_len, false);
        ASSERT_OK(bpf_socket_ratelimit_cleanup(UNIT(&service)));
        send_message(sender, user_socket, &user_sa, user_len, true);
        send_message(sender, root_socket, &root_sa, root_len, false);

        /* Stopping user@.service detaches even a map whose delegated fd is still held by the user. */
        bpf_socket_ratelimit_remove_user(UNIT(&user_manager));
        uid = UID_NOBODY;
        r = RET_NERRNO(sym_bpf_map_lookup_elem(
                              sym_bpf_map__fd(system.socket_ratelimit->maps.socket_ratelimit_maps), &uid, &id));
        ASSERT_EQ(r, -ENOENT);
        ASSERT_OK(bpf_socket_ratelimit_install(UNIT(&service), USEC_PER_HOUR, 1));
        send_message(sender, user_socket, &user_sa, user_len, true);
        send_message(sender, user_socket, &user_sa, user_len, true);
        again_fd = safe_close(again_fd);
        again_fd = ASSERT_OK(bpf_socket_ratelimit_get_user_map(&system, UID_NOBODY));
        ASSERT_NE(map_id(again_fd), map_id(user_fd));

        bpf_socket_ratelimit_remove_user(&root_unit);
        send_message(sender, root_socket, &root_sa, root_len, false);

        bpf_socket_ratelimit_destroy(system.socket_ratelimit);
        return 0;
}
