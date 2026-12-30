/* Local MCP automation for the Win32 PuTTY front end. All terminal access
 * runs on the window thread. The named pipe operations are overlapped. */

#include <sddl.h>
#include <wctype.h>

#ifndef PIPE_REJECT_REMOTE_CLIENTS
#define PIPE_REJECT_REMOTE_CLIENTS 0x00000008
#endif

#define MCP_TIMER_ID 0x82F1
#define MCP_APPROVAL_MS 40000
#define MCP_MAX_OUTPUT (96 * 1024)
#define MCP_MAX_COMMAND 2048

typedef enum {
    MCP_CONNECT, MCP_REQUEST, MCP_APPROVING, MCP_RESPONSE, MCP_DRAIN
} McpPhase;

typedef struct McpPeer {
    WinGuiSeat *wgs;
    HANDLE pipe;
    OVERLAPPED io;
    McpPhase phase;
    DWORD started, timeout, bytes, error;
    bool pending;
    char request[MCP_MAX_COMMAND + 7];
    strbuf *response;
    HWND approval;
    wchar_t *command;
    int command_length;
    strbuf *original_screen;
} McpPeer;

struct WinMcp {
    wchar_t session_id[37];
    McpPeer peers[2];
    McpPeer *writer;
};

static bool mcp_ready(WinGuiSeat *wgs)
{
    return !wgs->session_closed && !wgs->reconfiguring &&
        wgs->backend && wgs->ldisc && !wgs->term->userpass_state &&
        backend_connected(wgs->backend) && backend_sendok(wgs->backend);
}

static bool mcp_elapsed(McpPeer *peer)
{
    return peer->timeout && GetTickCount() - peer->started >= peer->timeout;
}

static void mcp_begin(McpPeer *peer, McpPhase phase, DWORD timeout)
{
    HANDLE event = peer->io.hEvent;
    ResetEvent(event);
    memset(&peer->io, 0, sizeof(peer->io));
    peer->io.hEvent = event;
    peer->started = GetTickCount();
    peer->timeout = timeout;
    peer->phase = phase;
    peer->bytes = 0;
    peer->error = 0;
    peer->pending = false;
}

static void mcp_result(McpPeer *peer, BOOL completed)
{
    if (!completed) {
        peer->error = GetLastError();
        peer->pending = peer->error == ERROR_IO_PENDING;
    }
}

static void mcp_cancel_io(McpPeer *peer)
{
    if (peer->pending) {
        DWORD bytes;
        CancelIo(peer->pipe);
        GetOverlappedResult(peer->pipe, &peer->io, &bytes, TRUE);
        peer->pending = false;
    }
}

static void mcp_listen(McpPeer *peer)
{
    mcp_cancel_io(peer);
    DisconnectNamedPipe(peer->pipe);
    if (peer->response) {
        strbuf_free(peer->response);
        peer->response = NULL;
    }
    mcp_begin(peer, MCP_CONNECT, 0);
    mcp_result(peer, ConnectNamedPipe(peer->pipe, &peer->io));
    if (peer->error == ERROR_PIPE_CONNECTED)
        peer->error = 0;
}

static strbuf *mcp_text_response(const char *text)
{
    strbuf *response = strbuf_new();
    put_data(response, text, strlen(text));
    return response;
}

static void mcp_reply(McpPeer *peer, strbuf *response)
{
    peer->response = response;
    mcp_begin(peer, MCP_RESPONSE, 3000);
    mcp_result(peer, WriteFile(peer->pipe, response->s, (DWORD)response->len,
                               &peer->bytes, &peer->io));
}

static void mcp_reply_text(McpPeer *peer, const char *text)
{
    mcp_reply(peer, mcp_text_response(text));
}

static bool mcp_client_waiting(McpPeer *peer)
{
    DWORD extra;
    return PeekNamedPipe(peer->pipe, NULL, 0, NULL, &extra, NULL) && !extra;
}

enum { MCP_APPROVAL_EXPIRED = 10, MCP_APPROVAL_GONE = 11 };

static void mcp_finish_approval(McpPeer *peer, int choice);

static INT_PTR CALLBACK mcp_approval_dialog(
    HWND dialog, UINT message, WPARAM wparam, LPARAM lparam)
{
    McpPeer *peer = (McpPeer *)GetWindowLongPtr(dialog, DWLP_USER);
    switch (message) {
      case WM_INITDIALOG:
        peer = (McpPeer *)lparam;
        SetWindowLongPtr(dialog, DWLP_USER, (LONG_PTR)peer);
        SetDlgItemTextW(dialog, IDC_MCP_WINDOW, peer->wgs->window_name);
        SetDlgItemTextW(dialog, IDC_MCP_SESSION, peer->wgs->mcp->session_id);
        SetDlgItemTextW(dialog, IDC_MCP_COMMAND, peer->command);
        return TRUE;
      case WM_COMMAND:
        if (LOWORD(wparam) == IDYES || LOWORD(wparam) == IDCANCEL) {
            mcp_finish_approval(peer, LOWORD(wparam));
            return TRUE;
        }
        break;
      case WM_CLOSE:
        mcp_finish_approval(peer, IDCANCEL);
        return TRUE;
    }
    return FALSE;
}

static bool mcp_valid_command(const wchar_t *command, int length)
{
    WORD classification[MCP_MAX_COMMAND];
    if (!GetStringTypeW(CT_CTYPE1, command, length, classification))
        return false;
    for (int i = 0; i < length; ++i) {
        wchar_t c = command[i];
        if ((classification[i] & C1_CNTRL) ||
            (c >= 0x200b && c <= 0x200f) ||
            (c >= 0x2028 && c <= 0x202e) ||
            (c >= 0x2060 && c <= 0x206f) || c == 0xfeff)
            return false;
    }
    return true;
}

static void mcp_send_command(McpPeer *peer, const wchar_t *command, int length)
{
    term_keyinputw(peer->wgs->term, command, length);
    term_keyinput(peer->wgs->term, -1, "\r", -2);
    mcp_reply_text(peer, "OK\nsent");
}

static void mcp_write(McpPeer *peer, const char *request)
{
    WinGuiSeat *wgs = peer->wgs;
    wchar_t command[MCP_MAX_COMMAND + 1];
    int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, request, -1,
                                     command, lenof(command)) - 1;
    if (length <= 0 || !mcp_valid_command(command, length)) {
        mcp_reply_text(peer, "ERR\nExpected one printable UTF-8 command line.");
        return;
    }
    if (wgs->mcp->writer || !mcp_ready(wgs) || !IsWindowEnabled(wgs->term_hwnd)) {
        mcp_reply_text(peer, "ERR\nSession is busy or not ready. No command was sent.");
        return;
    }
#ifndef PUTTY_MCP_REQUIRE_CONFIRMATION
    wchar_t confirm[2];
    if (GetEnvironmentVariableW(L"PUTTY_MCP_CONFIRM_WRITES", confirm, 2) != 1 ||
        confirm[0] != L'1') {
        mcp_send_command(peer, command, length);
        return;
    }
#endif
    peer->phase = MCP_APPROVING;
    peer->started = GetTickCount();
    peer->timeout = MCP_APPROVAL_MS;
    peer->command = snewn(length + 1, wchar_t);
    memcpy(peer->command, command, (length + 1) * sizeof(wchar_t));
    peer->command_length = length;
    peer->original_screen = term_mcp_snapshot(wgs->term, 400, false);
    wgs->mcp->writer = peer;
    peer->approval = CreateDialogParamW(
        GetModuleHandleW(NULL), MAKEINTRESOURCEW(IDD_MCP_APPROVAL),
        wgs->term_hwnd, mcp_approval_dialog, (LPARAM)peer);
    if (!peer->approval) {
        mcp_finish_approval(peer, IDCANCEL);
        return;
    }
    EnableWindow(wgs->term_hwnd, FALSE);
    ShowWindow(peer->approval, SW_SHOW);
}

static void mcp_finish_approval(McpPeer *peer, int choice)
{
    WinGuiSeat *wgs = peer->wgs;
    if (peer->approval) {
        EnableWindow(wgs->term_hwnd, TRUE);
        DestroyWindow(peer->approval);
        peer->approval = NULL;
    }
    wgs->mcp->writer = NULL;

    if (choice == MCP_APPROVAL_GONE || !mcp_client_waiting(peer)) {
        mcp_listen(peer);
    } else if (choice == MCP_APPROVAL_EXPIRED || mcp_elapsed(peer)) {
        mcp_reply_text(peer, "ERR\nRequest timed out. No command was sent.");
    } else if (choice != IDYES) {
        mcp_reply_text(peer, "ERR\nCommand was declined. No command was sent.");
    } else {
        bool changed = true;
        if (mcp_ready(wgs)) {
            strbuf *screen = term_mcp_snapshot(wgs->term, 400, false);
            changed = peer->original_screen->len != screen->len ||
                memcmp(peer->original_screen->s, screen->s, screen->len);
            strbuf_free(screen);
        }
        if (changed)
            mcp_reply_text(peer, "ERR\nTerminal contents changed. No command was sent.");
        else
            mcp_send_command(peer, peer->command, peer->command_length);
    }
    strbuf_free(peer->original_screen);
    peer->original_screen = NULL;
    sfree(peer->command);
    peer->command = NULL;
}

static bool mcp_dialog_message(WinGuiSeat *wgs, MSG *message)
{
    McpPeer *writer = wgs->mcp ? wgs->mcp->writer : NULL;
    return writer && writer->approval && IsDialogMessageW(writer->approval, message);
}

static void mcp_process_request(McpPeer *peer)
{
    WinGuiSeat *wgs = peer->wgs;
    int lines, scrollback, consumed = 0;
    char *request = peer->request;
    strbuf *reply;
    if (!peer->bytes || peer->bytes >= sizeof(peer->request) ||
        memchr(request, 0, peer->bytes)) {
        mcp_reply_text(peer, "ERR\nInvalid request.");
        return;
    }
    request[peer->bytes] = 0;

    if (!strcmp(request, "INFO")) {
        reply = mcp_text_response(wgs->session_closed ? "OK\ndisconnected\n" :
                                  mcp_ready(wgs) ? "OK\nready\n" : "OK\nconnecting\n");
        put_wc_to_mb(reply, CP_UTF8, wgs->window_name, wcslen(wgs->window_name), "?");
        mcp_reply(peer, reply);
    } else if (sscanf(request, "READ %3d %1d%n", &lines, &scrollback, &consumed) == 2 &&
               (DWORD)consumed == peer->bytes && lines > 0 && lines <= 400 &&
               (scrollback == 0 || scrollback == 1)) {
        if (!mcp_ready(wgs)) {
            mcp_reply_text(peer, "ERR\nComplete authentication and dismiss connection prompts first.");
            return;
        }
        strbuf *snapshot = term_mcp_snapshot(wgs->term, lines, scrollback != 0);
        size_t start = snapshot->len > MCP_MAX_OUTPUT ? snapshot->len - MCP_MAX_OUTPUT : 0;
        while (start < snapshot->len && ((unsigned char)snapshot->s[start] & 0xc0) == 0x80)
            ++start;
        reply = mcp_text_response(start ? "TRUNCATED\n" : "OK\n");
        put_data(reply, snapshot->s + start, snapshot->len - start);
        strbuf_free(snapshot);
        mcp_reply(peer, reply);
    } else if (!strncmp(request, "WRITE ", 6)) {
        mcp_write(peer, request + 6);
    } else {
        mcp_reply_text(peer, "ERR\nUnknown request.");
    }
}

static VOID CALLBACK mcp_timer(HWND hwnd, UINT message, UINT_PTR id, DWORD tick)
{
    WinGuiSeat *wgs = (WinGuiSeat *)GetWindowLongPtr(hwnd, GWLP_USERDATA);
    for (size_t i = 0; wgs && wgs->mcp && i < lenof(wgs->mcp->peers); ++i) {
        McpPeer *peer = &wgs->mcp->peers[i];
        if (peer->phase == MCP_APPROVING) {
            if (mcp_elapsed(peer))
                mcp_finish_approval(peer, MCP_APPROVAL_EXPIRED);
            else if (!mcp_client_waiting(peer))
                mcp_finish_approval(peer, MCP_APPROVAL_GONE);
            continue;
        }
        if (mcp_elapsed(peer)) {
            mcp_listen(peer);
            continue;
        }
        if (peer->pending) {
            if (WaitForSingleObject(peer->io.hEvent, 0) != WAIT_OBJECT_0)
                continue;
            peer->pending = false;
            peer->error = GetOverlappedResult(peer->pipe, &peer->io, &peer->bytes, FALSE)
                ? ERROR_SUCCESS : GetLastError();
        }
        if (peer->error) {
            mcp_listen(peer);
        } else if (peer->phase == MCP_CONNECT) {
            mcp_begin(peer, MCP_REQUEST, 3000);
            mcp_result(peer, ReadFile(peer->pipe, peer->request, sizeof(peer->request),
                                      &peer->bytes, &peer->io));
        } else if (peer->phase == MCP_REQUEST) {
            mcp_process_request(peer);
        } else if (peer->phase == MCP_RESPONSE) {
            /* DisconnectNamedPipe discards unread output. Wait for the client
             * to close its end after reading the response. */
            mcp_begin(peer, MCP_DRAIN, 5000);
            mcp_result(peer, ReadFile(peer->pipe, peer->request, 1, &peer->bytes, &peer->io));
        } else {
            mcp_listen(peer);
        }
    }
}

static PSECURITY_DESCRIPTOR mcp_pipe_security(void)
{
    HANDLE token;
    DWORD length = 0;
    TOKEN_USER *user = NULL;
    wchar_t *sid = NULL;
    PSECURITY_DESCRIPTOR descriptor = NULL;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
        return NULL;
    GetTokenInformation(token, TokenUser, NULL, 0, &length);
    if (length) {
        user = (TOKEN_USER *)snewn(length, unsigned char);
        if (GetTokenInformation(token, TokenUser, user, length, &length) &&
            ConvertSidToStringSidW(user->User.Sid, &sid)) {
            wchar_t text[384];
            int written = _snwprintf(text, lenof(text), L"O:%lsD:P(A;;GA;;;%ls)", sid, sid);
            if (written > 0 && (size_t)written < lenof(text))
                ConvertStringSecurityDescriptorToSecurityDescriptorW(
                    text, SDDL_REVISION_1, &descriptor, NULL);
            LocalFree(sid);
        }
        sfree(user);
    }
    CloseHandle(token);
    return descriptor;
}

static void mcp_stop(WinGuiSeat *wgs)
{
    if (!wgs->mcp)
        return;
    KillTimer(wgs->term_hwnd, MCP_TIMER_ID);
    for (size_t i = 0; i < lenof(wgs->mcp->peers); ++i) {
        McpPeer *peer = &wgs->mcp->peers[i];
        if (peer->pipe && peer->pipe != INVALID_HANDLE_VALUE) {
            mcp_cancel_io(peer);
            CloseHandle(peer->pipe);
        }
        if (peer->io.hEvent)
            CloseHandle(peer->io.hEvent);
        if (peer->response)
            strbuf_free(peer->response);
        if (peer->approval)
            DestroyWindow(peer->approval);
        if (peer->original_screen)
            strbuf_free(peer->original_screen);
        sfree(peer->command);
    }
    sfree(wgs->mcp);
    wgs->mcp = NULL;
}

static void mcp_start(WinGuiSeat *wgs)
{
    GUID guid;
    wchar_t braces[39], path[64];
    if (FAILED(CoCreateGuid(&guid)) || !StringFromGUID2(&guid, braces, lenof(braces)))
        return;

    PSECURITY_DESCRIPTOR descriptor = mcp_pipe_security();
    if (!descriptor)
        return;
    SECURITY_ATTRIBUTES attrs = { sizeof(attrs), descriptor, FALSE };

    wgs->mcp = snew(struct WinMcp);
    memset(wgs->mcp, 0, sizeof(*wgs->mcp));
    for (size_t i = 0; i < 36; ++i)
        wgs->mcp->session_id[i] = towlower(braces[i + 1]);
    _snwprintf(path, lenof(path), L"\\\\.\\pipe\\putty-mcp-%ls", wgs->mcp->session_id);
    bool ready = true;
    for (size_t i = 0; i < lenof(wgs->mcp->peers); ++i) {
        McpPeer *peer = &wgs->mcp->peers[i];
        peer->wgs = wgs;
        peer->pipe = CreateNamedPipeW(
            path, PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED |
            (i == 0 ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0),
            PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
            lenof(wgs->mcp->peers), MCP_MAX_OUTPUT + 64, sizeof(peer->request),
            0, &attrs);
        peer->io.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
        if (peer->pipe == INVALID_HANDLE_VALUE || !peer->io.hEvent) {
            ready = false;
            break;
        }
        mcp_listen(peer);
    }
    LocalFree(descriptor);
    if (!ready || !SetTimer(wgs->term_hwnd, MCP_TIMER_ID, 25, mcp_timer))
        mcp_stop(wgs);
}
