"""Message-mode transport for PuTTY's same-user Windows named pipes."""

import _winapi
import ctypes
import os
import time
from ctypes import wintypes
from multiprocessing.connection import PipeConnection

PIPE_DIRECTORY = "\\\\.\\pipe\\"
PIPE_PREFIX = "putty-mcp-"
SECURITY_IDENTIFICATION = 0x00010000
SECURITY_SQOS_PRESENT = 0x00100000
TOKEN_QUERY = 0x0008
TOKEN_USER = 1
SE_FILE_OBJECT = 1
OWNER_SECURITY_INFORMATION = 1

_advapi = ctypes.WinDLL("advapi32", use_last_error=True)
_kernel = ctypes.WinDLL("kernel32", use_last_error=True)
_handle = wintypes.HANDLE
_dword = wintypes.DWORD
_pointer = ctypes.c_void_p
_get_process = _kernel.GetCurrentProcess
_get_process.restype = _handle
_local_free = _kernel.LocalFree
_local_free.argtypes = [_pointer]
_local_free.restype = _pointer
_open_token = _advapi.OpenProcessToken
_open_token.argtypes = [_handle, _dword, ctypes.POINTER(_handle)]
_open_token.restype = wintypes.BOOL
_get_token = _advapi.GetTokenInformation
_get_token.argtypes = [_handle, ctypes.c_int, _pointer, _dword, ctypes.POINTER(_dword)]
_get_token.restype = wintypes.BOOL
_get_security = _advapi.GetSecurityInfo
_get_security.argtypes = [_handle, ctypes.c_int, _dword, ctypes.POINTER(_pointer),
                          _pointer, _pointer, _pointer, ctypes.POINTER(_pointer)]
_get_security.restype = _dword
_equal_sid = _advapi.EqualSid
_equal_sid.argtypes = [_pointer, _pointer]
_equal_sid.restype = wintypes.BOOL


def _require_same_owner(pipe):
    token = _handle()
    if not _open_token(_get_process(), TOKEN_QUERY, ctypes.byref(token)):
        raise ctypes.WinError(ctypes.get_last_error())
    try:
        size = _dword()
        _get_token(token, TOKEN_USER, None, 0, ctypes.byref(size))
        if not size.value:
            raise ctypes.WinError(ctypes.get_last_error())
        user = ctypes.create_string_buffer(size.value)
        if not _get_token(token, TOKEN_USER, user, size.value, ctypes.byref(size)):
            raise ctypes.WinError(ctypes.get_last_error())
        user_sid = ctypes.cast(user, ctypes.POINTER(_pointer))[0]
        owner, descriptor = _pointer(), _pointer()
        status = _get_security(pipe, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION,
                               ctypes.byref(owner), None, None, None, ctypes.byref(descriptor))
        if status:
            raise ctypes.WinError(status)
        try:
            if not owner.value or not _equal_sid(owner, user_sid):
                raise PermissionError("The PuTTY pipe belongs to a different Windows user.")
        finally:
            _local_free(descriptor)
    finally:
        _winapi.CloseHandle(token.value)


def list_session_candidates():
    return [name[len(PIPE_PREFIX):] for name in os.listdir(PIPE_DIRECTORY)
            if name.startswith(PIPE_PREFIX)]


def connect(session_id, timeout):
    path = PIPE_DIRECTORY + PIPE_PREFIX + session_id
    deadline = time.monotonic() + timeout
    while True:
        try:
            handle = _winapi.CreateFile(
                path, _winapi.GENERIC_READ | _winapi.GENERIC_WRITE,
                0, _winapi.NULL, _winapi.OPEN_EXISTING,
                _winapi.FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION,
                _winapi.NULL,
            )
            break
        except OSError as error:
            if error.winerror != _winapi.ERROR_PIPE_BUSY or time.monotonic() >= deadline:
                raise
            time.sleep(0.025)
    try:
        _require_same_owner(handle)
        _winapi.SetNamedPipeHandleState(handle, _winapi.PIPE_READMODE_MESSAGE, None, None)
        return PipeConnection(handle)
    except BaseException:
        _winapi.CloseHandle(handle)
        raise
