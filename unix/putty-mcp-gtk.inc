/* Local automation for the separately built PuTTY GTK client. */
#include <glib-unix.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>

#define MCP_MAX_COMMAND 2048
#define MCP_MAX_OUTPUT (96 * 1024)
#define MCP_APPROVAL_SECONDS 40

typedef struct McpPeer {
    GtkFrontend *inst;
    int fd;
    guint input_source, deadline;
    gint64 approval_expires_at;
    GtkWidget *dialog;
    char *command, *screen_at_request;
#ifdef __APPLE__
    char request[MCP_MAX_COMMAND + 7];
    size_t request_used, response_length, response_sent;
    char *response;
#endif
} McpPeer;

static bool mcp_session_ready(GtkFrontend *inst)
{
    if (inst->exited || !inst->backend || !inst->ldisc ||
        !backend_connected(inst->backend) || !backend_sendok(inst->backend))
        return false;
    for (size_t i = 0; i < DIALOG_SLOT_LIMIT; i++)
        if (inst->dialogs[i])
            return false;
    return true;
}

static void mcp_peer_free(McpPeer *peer)
{
    GtkFrontend *inst = peer->inst;
    if (peer->input_source)
        g_source_remove(peer->input_source);
    if (peer->deadline)
        g_source_remove(peer->deadline);
    if (peer->dialog)
        gtk_widget_destroy(peer->dialog);
    close(peer->fd);
    inst->mcp_peers = g_list_remove(inst->mcp_peers, peer);
    if (inst->mcp_writer == peer)
        inst->mcp_writer = NULL;
    g_free(peer->command);
    g_free(peer->screen_at_request);
#ifdef __APPLE__
    g_free(peer->response);
#endif
    g_free(peer);
}

#ifdef __APPLE__
/* Darwin uses a stream socket. Responses carry a 32-bit network-order length. */
static gboolean mcp_flush(gint fd, GIOCondition condition, gpointer data)
{
    McpPeer *peer = data;
    if (condition & G_IO_OUT) {
        ssize_t sent = send(fd, peer->response + peer->response_sent,
                            peer->response_length - peer->response_sent, 0);
        if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
            return G_SOURCE_CONTINUE;
        if (sent > 0) {
            peer->response_sent += sent;
            if (peer->response_sent < peer->response_length)
                return G_SOURCE_CONTINUE;
        }
    }
    peer->input_source = 0;
    mcp_peer_free(peer);
    return G_SOURCE_REMOVE;
}

static gboolean mcp_flush_expired(gpointer data)
{
    McpPeer *peer = data;
    peer->deadline = 0;
    mcp_peer_free(peer);
    return G_SOURCE_REMOVE;
}
#endif

static void mcp_reply(McpPeer *peer, const char *result)
{
#ifdef __APPLE__
    if (peer->input_source)
        g_source_remove(peer->input_source);
    if (peer->deadline)
        g_source_remove(peer->deadline);
    if (peer->dialog) {
        gtk_widget_destroy(peer->dialog);
        peer->dialog = NULL;
    }
    if (peer->inst->mcp_writer == peer)
        peer->inst->mcp_writer = NULL;
    guint32 length = strlen(result);
    guint32 header = GUINT32_TO_BE(length);
    peer->response_length = sizeof(header) + length;
    peer->response = g_malloc(peer->response_length);
    memcpy(peer->response, &header, sizeof(header));
    memcpy(peer->response + sizeof(header), result, length);
    peer->input_source =
        g_unix_fd_add(peer->fd, G_IO_OUT | G_IO_HUP | G_IO_ERR, mcp_flush, peer);
    peer->deadline = g_timeout_add_seconds(3, mcp_flush_expired, peer);
#else
    send(peer->fd, result, strlen(result), MSG_DONTWAIT | MSG_NOSIGNAL);
    mcp_peer_free(peer);
#endif
}

static gboolean mcp_expired(gpointer data)
{
    McpPeer *peer = data;
    peer->deadline = 0;
    mcp_reply(peer, "ERR\nRequest timed out. No command was sent.");
    return G_SOURCE_REMOVE;
}

static char *mcp_screen_fingerprint(GtkFrontend *inst)
{
    strbuf *screen = term_mcp_snapshot(inst->term, 400, false);
    char *digest = g_compute_checksum_for_data(
        G_CHECKSUM_SHA256, (const guchar *)screen->s, screen->len);
    strbuf_free(screen);
    return digest;
}

static void mcp_send_command(McpPeer *peer, const char *command)
{
    term_keyinput(peer->inst->term, CS_UTF8, command, strlen(command));
    term_keyinput(peer->inst->term, -1, "\r", -2);
    mcp_reply(peer, "OK\nsent");
}

static void mcp_approve(GtkDialog *dialog, gint response, gpointer data)
{
    McpPeer *peer = data;
    GtkFrontend *inst = peer->inst;
    char probe;
    ssize_t pending = recv(peer->fd, &probe, 1, MSG_PEEK | MSG_DONTWAIT);
    if (response != GTK_RESPONSE_ACCEPT) {
        mcp_reply(peer, "ERR\nCommand was declined. No command was sent.");
    } else if (pending != -1 || (errno != EAGAIN && errno != EWOULDBLOCK)) {
        mcp_peer_free(peer);
    } else if (!mcp_session_ready(inst)) {
        mcp_reply(peer, "ERR\nSession is no longer ready. No command was sent.");
    } else {
        char *digest = mcp_screen_fingerprint(inst);
        bool changed = strcmp(digest, peer->screen_at_request) != 0;
        g_free(digest);
        if (changed) {
            mcp_reply(peer, "ERR\nTerminal contents changed. No command was sent.");
            return;
        }
        if (g_get_monotonic_time() >= peer->approval_expires_at) {
            mcp_reply(peer, "ERR\nRequest timed out. No command was sent.");
            return;
        }
        mcp_send_command(peer, peer->command);
    }
}

static void mcp_request_write(McpPeer *peer, const char *command)
{
    GtkFrontend *inst = peer->inst;
    size_t length = strlen(command);

    if (!length || length > MCP_MAX_COMMAND || !g_utf8_validate(command, -1, NULL)) {
        mcp_reply(peer, "ERR\nExpected a non-empty UTF-8 command of at most 2048 bytes.");
        return;
    }
    for (const char *p = command; *p; p = g_utf8_next_char(p)) {
        gunichar ch = g_utf8_get_char(p);
        if (g_unichar_iscntrl(ch) || g_unichar_type(ch) == G_UNICODE_FORMAT ||
            ch == 0x2028 || ch == 0x2029) {
            mcp_reply(peer, "ERR\nOnly one printable command line is supported.");
            return;
        }
    }
    if (inst->mcp_writer || !mcp_session_ready(inst)) {
        mcp_reply(peer, "ERR\nSession is busy or not ready. No command was sent.");
        return;
    }

#ifndef PUTTY_MCP_REQUIRE_CONFIRMATION
    if (g_strcmp0(g_getenv("PUTTY_MCP_CONFIRM_WRITES"), "1") != 0) {
        mcp_send_command(peer, command);
        return;
    }
#endif

    inst->mcp_writer = peer;
    peer->command = g_strdup(command);
    peer->screen_at_request = mcp_screen_fingerprint(inst);
    g_source_remove(peer->deadline);
    peer->approval_expires_at =
        g_get_monotonic_time() + (gint64)MCP_APPROVAL_SECONDS * G_USEC_PER_SEC;
    peer->deadline = g_timeout_add(MCP_APPROVAL_SECONDS * 1000, mcp_expired, peer);

    peer->dialog = gtk_message_dialog_new(
        GTK_WINDOW(inst->window), GTK_DIALOG_MODAL,
        GTK_MESSAGE_QUESTION, GTK_BUTTONS_NONE, "%s", "Allow PuTTY MCP command?");
    gtk_window_set_title(GTK_WINDOW(peer->dialog), "Allow PuTTY MCP command?");
    const char *title = gtk_window_get_title(GTK_WINDOW(inst->window));
    gtk_message_dialog_format_secondary_text(
        GTK_MESSAGE_DIALOG(peer->dialog),
        "Window: %s\nSession: %s\n\n%s\n\n"
        "Verify the terminal is at the intended empty shell prompt before sending.",
        title ? title : "PuTTY", inst->mcp_session_id, command);
    gtk_dialog_add_buttons(GTK_DIALOG(peer->dialog),
                           "_Cancel", GTK_RESPONSE_CANCEL, "_Send", GTK_RESPONSE_ACCEPT, NULL);
    gtk_dialog_set_default_response(GTK_DIALOG(peer->dialog), GTK_RESPONSE_CANCEL);
    gtk_window_set_focus_on_map(GTK_WINDOW(peer->dialog), TRUE);
    g_signal_connect(peer->dialog, "response", G_CALLBACK(mcp_approve), peer);
    gtk_widget_show(peer->dialog);
}

static void mcp_read_terminal(McpPeer *peer, int lines, bool scrollback)
{
    if (!mcp_session_ready(peer->inst) && !peer->inst->exited) {
        mcp_reply(peer, "ERR\nComplete authentication and dismiss connection prompts first.");
        return;
    }
    strbuf *snapshot = term_mcp_snapshot(peer->inst->term, lines, scrollback);
    size_t start = snapshot->len > MCP_MAX_OUTPUT ? snapshot->len - MCP_MAX_OUTPUT : 0;
    while (start < snapshot->len && ((unsigned char)snapshot->s[start] & 0xc0) == 0x80)
        start++;
    char *result = g_strdup_printf("%s\n%s", start ? "TRUNCATED" : "OK", snapshot->s + start);
    strbuf_free(snapshot);
    mcp_reply(peer, result);
    g_free(result);
}

static void mcp_dispatch(McpPeer *peer, const char *request, size_t size)
{
    GtkFrontend *inst = peer->inst;
    int lines, scrollback, consumed = 0;
    if (strcmp(request, "INFO") == 0) {
        const char *title = gtk_window_get_title(GTK_WINDOW(inst->window));
        char *result = g_strdup_printf("OK\n%s\n%s", inst->exited ? "disconnected" :
                                      mcp_session_ready(inst) ? "ready" : "connecting",
                                      title ? title : "PuTTY");
        mcp_reply(peer, result);
        g_free(result);
    } else if (sscanf(request, "READ %3d %1d%n", &lines, &scrollback, &consumed) == 2 &&
               consumed == size && lines > 0 && lines <= 400 &&
               (scrollback == 0 || scrollback == 1)) {
        mcp_read_terminal(peer, lines, scrollback != 0);
    } else if (g_str_has_prefix(request, "WRITE ")) {
        mcp_request_write(peer, request + 6);
    } else {
        mcp_reply(peer, "ERR\nUnknown request.");
    }
}

static gboolean mcp_receive(gint fd, GIOCondition condition, gpointer data)
{
    McpPeer *peer = data;
#ifdef __APPLE__
    char *request = peer->request;
    size_t capacity = sizeof(peer->request);
    ssize_t received = (condition & G_IO_IN) ?
        recv(fd, request + peer->request_used, capacity - peer->request_used, 0) : 0;
    if (received < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
        return G_SOURCE_CONTINUE;
    if (received > 0) {
        peer->request_used += received;
        char *newline = memchr(request, '\n', peer->request_used);
        if (!newline && peer->request_used < capacity)
            return G_SOURCE_CONTINUE;
        peer->input_source = 0;
        if (!newline || newline != request + peer->request_used - 1 ||
            newline == request || memchr(request, 0, newline - request)) {
            mcp_reply(peer, "ERR\nInvalid request.");
        } else {
            *newline = 0;
            mcp_dispatch(peer, request, newline - request);
        }
        return G_SOURCE_REMOVE;
    }
    peer->input_source = 0;
    mcp_peer_free(peer);
#else
    char request[MCP_MAX_COMMAND + 7];
    ssize_t size = (condition & G_IO_IN) ? recv(fd, request, sizeof(request), MSG_TRUNC) : 0;
    peer->input_source = 0;
    if (size <= 0) {
        mcp_peer_free(peer);
    } else if ((size_t)size >= sizeof(request) || memchr(request, 0, size)) {
        mcp_reply(peer, "ERR\nInvalid request.");
    } else {
        request[size] = 0;
        mcp_dispatch(peer, request, size);
    }
#endif
    return G_SOURCE_REMOVE;
}

#ifdef __APPLE__
static bool mcp_set_fd_flags(int fd)
{
    return fcntl(fd, F_SETFD, FD_CLOEXEC) == 0 &&
        g_unix_set_fd_nonblocking(fd, TRUE, NULL);
}
#endif

static gboolean mcp_accept(gint fd, GIOCondition condition, gpointer data)
{
    GtkFrontend *inst = data;
#ifdef __APPLE__
    int client = accept(fd, NULL, NULL);
    if (client < 0)
        return G_SOURCE_CONTINUE;
    uid_t uid;
    gid_t gid;
    int no_sigpipe = 1;
    bool authorized = getpeereid(client, &uid, &gid) == 0 && uid == geteuid() &&
        mcp_set_fd_flags(client) &&
        setsockopt(client, SOL_SOCKET, SO_NOSIGPIPE, &no_sigpipe, sizeof(no_sigpipe)) == 0;
#else
    int client = accept4(fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (client < 0)
        return G_SOURCE_CONTINUE;
    struct ucred credentials;
    socklen_t length = sizeof(credentials);
    bool authorized =
        getsockopt(client, SOL_SOCKET, SO_PEERCRED, &credentials, &length) == 0 &&
        credentials.uid == geteuid();
#endif
    if (!authorized || g_list_length(inst->mcp_peers) >= 12) {
        close(client);
        return G_SOURCE_CONTINUE;
    }

    McpPeer *peer = g_new0(McpPeer, 1);
    peer->inst = inst;
    peer->fd = client;
    inst->mcp_peers = g_list_prepend(inst->mcp_peers, peer);
    peer->input_source = g_unix_fd_add(client, G_IO_IN | G_IO_HUP | G_IO_ERR, mcp_receive, peer);
    peer->deadline = g_timeout_add_seconds(3, mcp_expired, peer);
    return G_SOURCE_CONTINUE;
}

static bool mcp_private_dir(const char *path)
{
    struct stat info;
    if (mkdir(path, 0700) != 0 && errno != EEXIST)
        return false;
    return lstat(path, &info) == 0 && S_ISDIR(info.st_mode) &&
        info.st_uid == geteuid() && (info.st_mode & 0777) == 0700;
}

static void mcp_start(GtkFrontend *inst)
{
    struct sockaddr_un address = { .sun_family = AF_UNIX };
    char *directory = g_strdup_printf("/tmp/putty-mcp-%lu", (unsigned long)geteuid());
    if (!mcp_private_dir(directory)) {
        g_warning("PuTTY MCP: cannot use the private socket directory");
        g_free(directory);
        return;
    }

    char *id = g_uuid_string_random();
    char *path = g_strdup_printf("%s/%s.sock", directory, id);
    g_free(directory);
#ifdef __APPLE__
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd >= 0 && !mcp_set_fd_flags(fd))
        goto failed;
#else
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
#endif
    if (fd < 0 || strlen(path) >= sizeof(address.sun_path))
        goto failed;
    memcpy(address.sun_path, path, strlen(path) + 1);
    socklen_t address_length = sizeof(address);
#ifdef __APPLE__
    address.sun_len = address_length = SUN_LEN(&address);
#endif
    if (bind(fd, (struct sockaddr *)&address, address_length) != 0)
        goto failed;
    if (chmod(path, 0600) != 0 || listen(fd, 8) != 0) {
        unlink(path);
        goto failed;
    }
    inst->mcp_session_id = id;
    inst->mcp_socket_path = path;
    inst->mcp_fd = fd;
    inst->mcp_listener = g_unix_fd_add(fd, G_IO_IN, mcp_accept, inst);
    return;

  failed:
    g_warning("PuTTY MCP: cannot create the session socket");
    if (fd >= 0)
        close(fd);
    g_free(path);
    g_free(id);
}

static void mcp_stop(GtkFrontend *inst)
{
    while (inst->mcp_peers) {
#ifdef __APPLE__
        mcp_peer_free(inst->mcp_peers->data);
#else
        mcp_reply(inst->mcp_peers->data, "ERR\nWindow closed. No pending command was sent.");
#endif
    }
    if (inst->mcp_listener) {
        g_source_remove(inst->mcp_listener);
        close(inst->mcp_fd);
        unlink(inst->mcp_socket_path);
        g_free(inst->mcp_socket_path);
        g_free(inst->mcp_session_id);
        inst->mcp_listener = 0;
    }
}
