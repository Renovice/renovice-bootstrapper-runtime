#include "content_overlay.hpp"

#include "config.hpp"
#include "content_overlay_core.hpp"
#include "content_packages_core.hpp"
#include "packages_merge_core.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <winsock2.h>
#include <windows.h>

#include "../owf_console.hpp"

namespace renovice::content_overlay
{
namespace
{
using CreateFileWFn = HANDLE(WINAPI*)(
	LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
using CloseHandleFn = BOOL(WINAPI*)(HANDLE);
using GetFileSizeExFn = BOOL(WINAPI*)(HANDLE, PLARGE_INTEGER);
using GetFileInformationByHandleFn = BOOL(WINAPI*)(HANDLE, LPBY_HANDLE_FILE_INFORMATION);
using GetFileAttributesExWFn = BOOL(WINAPI*)(LPCWSTR, GET_FILEEX_INFO_LEVELS, LPVOID);
using SetFilePointerExFn = BOOL(WINAPI*)(HANDLE, LARGE_INTEGER, PLARGE_INTEGER, DWORD);
using CreateIoCompletionPortFn = HANDLE(WINAPI*)(HANDLE, HANDLE, ULONG_PTR, DWORD);
using ReadFileFn = BOOL(WINAPI*)(HANDLE, LPVOID, DWORD, LPDWORD, LPOVERLAPPED);
using ReadFileExFn = BOOL(WINAPI*)(
	HANDLE, LPVOID, DWORD, LPOVERLAPPED, LPOVERLAPPED_COMPLETION_ROUTINE);

struct PayloadEntry
{
	std::filesystem::path disk_path;
	std::shared_ptr<const std::vector<std::uint8_t>> bytes;
};

struct ArchiveState
{
	std::string archive_name;
	std::string archive_lower;
	std::filesystem::path stock_cache_disk_path;
	std::uint64_t stock_cache_size = 0;
	std::uint64_t virtual_cache_size = 0;
	std::shared_ptr<const std::vector<std::uint8_t>> virtual_toc;
	std::vector<VirtualSpan> spans;
	std::vector<PayloadEntry> payloads;
};

struct Snapshot
{
	std::unordered_map<std::string, std::shared_ptr<const ArchiveState>> archives;
	std::size_t total_entries = 0;
};

struct TrackedHandle
{
	CacheFileKind kind = CacheFileKind::None;
	std::string archive_lower;
	bool overlapped = false;
	std::uint64_t file_pointer = 0;
	HANDLE iocp_handle = nullptr;
	ULONG_PTR completion_key = 0;
};

struct PatchedIatSlot
{
	void** slot = nullptr;
	void* original = nullptr;
};

struct ApcCompletionPayload
{
	LPOVERLAPPED_COMPLETION_ROUTINE routine = nullptr;
	DWORD error_code = 0;
	DWORD bytes_transferred = 0;
	LPOVERLAPPED overlapped = nullptr;
};

VOID CALLBACK virtual_read_apc_trampoline(ULONG_PTR param)
{
	auto* payload = reinterpret_cast<ApcCompletionPayload*>(param);
	if (payload == nullptr) return;
	const auto routine = payload->routine;
	const DWORD err = payload->error_code;
	const DWORD transferred = payload->bytes_transferred;
	LPOVERLAPPED ov = payload->overlapped;
	delete payload;
	if (routine != nullptr)
	{
		routine(err, transferred, ov);
	}
}

std::atomic<std::shared_ptr<const Snapshot>> active_snapshot{ std::make_shared<Snapshot>() };
SRWLOCK handles_lock = SRWLOCK_INIT;
std::unordered_map<HANDLE, TrackedHandle> tracked_handles;
std::atomic<std::size_t> tracked_handle_count{ 0 };
std::atomic_bool hooks_installed{ false };

CreateFileWFn orig_CreateFileW = nullptr;
CloseHandleFn orig_CloseHandle = nullptr;
GetFileSizeExFn orig_GetFileSizeEx = nullptr;
GetFileInformationByHandleFn orig_GetFileInformationByHandle = nullptr;
GetFileAttributesExWFn orig_GetFileAttributesExW = nullptr;
SetFilePointerExFn orig_SetFilePointerEx = nullptr;
CreateIoCompletionPortFn orig_CreateIoCompletionPort = nullptr;
ReadFileFn orig_ReadFile = nullptr;
ReadFileExFn orig_ReadFileEx = nullptr;

std::filesystem::path executable_directory()
{
	std::wstring buffer(MAX_PATH, L'\0');
	for (;;)
	{
		const DWORD len = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
		if (len == 0) return std::filesystem::current_path();
		if (len < buffer.size())
		{
			buffer.resize(len);
			return std::filesystem::path(buffer).parent_path();
		}
		buffer.resize(buffer.size() * 2);
	}
}

bool read_file_bytes(const std::filesystem::path& path, std::vector<std::uint8_t>& out)
{
	out.clear();
	std::error_code ec;
	const auto size = std::filesystem::file_size(path, ec);
	if (ec || size > static_cast<std::uintmax_t>(INT32_MAX))
	{
		return false;
	}
	out.resize(static_cast<std::size_t>(size));
	if (size == 0) return true;
	std::ifstream stream(path, std::ios::binary);
	return stream && static_cast<bool>(stream.read(
		reinterpret_cast<char*>(out.data()),
		static_cast<std::streamsize>(out.size())));
}

bool read_stock_prefix_direct(
	const std::filesystem::path& stock_cache_path,
	std::uint64_t offset,
	std::uint8_t* dst,
	std::size_t len,
	std::size_t& actual_out)
{
	actual_out = 0;
	if (len == 0) return true;
	HANDLE h = ::CreateFileW(
		stock_cache_path.c_str(),
		GENERIC_READ,
		FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
		nullptr,
		OPEN_EXISTING,
		FILE_ATTRIBUTE_NORMAL,
		nullptr);
	if (h == INVALID_HANDLE_VALUE) return false;

	LARGE_INTEGER pos{};
	pos.QuadPart = static_cast<LONGLONG>(offset);
	bool ok = ::SetFilePointerEx(h, pos, nullptr, FILE_BEGIN) != FALSE;
	std::size_t total = 0;
	while (ok && total < len)
	{
		const DWORD chunk = static_cast<DWORD>((std::min)(
			len - total, static_cast<std::size_t>(0x40000000u)));
		DWORD got = 0;
		if (!::ReadFile(h, dst + total, chunk, &got, nullptr))
		{
			ok = false;
			break;
		}
		if (got == 0) break;
		total += got;
	}
	::CloseHandle(h);
	actual_out = total;
	return ok;
}

BOOL complete_virtual_read(
	HANDLE handle,
	bool has_overlapped,
	HANDLE iocp_handle,
	ULONG_PTR completion_key,
	LPOVERLAPPED ov,
	LPDWORD out_bytes_read,
	LPOVERLAPPED_COMPLETION_ROUTINE apc_routine,
	std::uint64_t read_offset,
	DWORD bytes_copied)
{
	if (apc_routine != nullptr && ov != nullptr)
	{
		ov->Internal = 0; // STATUS_SUCCESS
		ov->InternalHigh = bytes_copied;
		auto* payload = new ApcCompletionPayload{ apc_routine, ERROR_SUCCESS, bytes_copied, ov };
		if (QueueUserAPC(&virtual_read_apc_trampoline, GetCurrentThread(),
			reinterpret_cast<ULONG_PTR>(payload)) == 0)
		{
			delete payload;
			SetLastError(ERROR_NOT_ENOUGH_MEMORY);
			return FALSE;
		}
		SetLastError(ERROR_SUCCESS);
		return TRUE;
	}

	if (ov != nullptr)
	{
		ov->Internal = 0; // STATUS_SUCCESS
		ov->InternalHigh = bytes_copied;
		const std::uintptr_t event_raw = reinterpret_cast<std::uintptr_t>(ov->hEvent);
		const bool skip_iocp = (event_raw & 1u) != 0;
		HANDLE real_event = reinterpret_cast<HANDLE>(event_raw & ~std::uintptr_t{1});

		if (iocp_handle != nullptr && !skip_iocp)
		{
			if (real_event != nullptr)
			{
				SetEvent(real_event);
			}
			PostQueuedCompletionStatus(iocp_handle, bytes_copied, completion_key, ov);
			SetLastError(ERROR_IO_PENDING);
			return FALSE;
		}

		if (real_event != nullptr)
		{
			SetEvent(real_event);
		}
		if (out_bytes_read != nullptr)
		{
			*out_bytes_read = bytes_copied;
		}
		SetLastError(ERROR_SUCCESS);
		return TRUE;
	}

	if (!has_overlapped)
	{
		AcquireSRWLockExclusive(&handles_lock);
		if (auto it = tracked_handles.find(handle); it != tracked_handles.end())
		{
			it->second.file_pointer = read_offset + bytes_copied;
		}
		ReleaseSRWLockExclusive(&handles_lock);
	}
	if (out_bytes_read != nullptr)
	{
		*out_bytes_read = bytes_copied;
	}
	SetLastError(ERROR_SUCCESS);
	return TRUE;
}

bool lookup_tracked_handle(HANDLE handle, TrackedHandle& out)
{
	if (tracked_handle_count.load(std::memory_order_acquire) == 0) return false;
	AcquireSRWLockShared(&handles_lock);
	const auto it = tracked_handles.find(handle);
	const bool found = (it != tracked_handles.end());
	if (found) out = it->second;
	ReleaseSRWLockShared(&handles_lock);
	return found;
}

std::shared_ptr<const ArchiveState> lookup_archive(const std::string& archive_lower)
{
	const auto snap = active_snapshot.load(std::memory_order_acquire);
	if (!snap) return nullptr;
	const auto it = snap->archives.find(archive_lower);
	return (it == snap->archives.end()) ? nullptr : it->second;
}

HANDLE WINAPI hook_CreateFileW(
	LPCWSTR lpFileName,
	DWORD dwDesiredAccess,
	DWORD dwShareMode,
	LPSECURITY_ATTRIBUTES lpSecurityAttributes,
	DWORD dwCreationDisposition,
	DWORD dwFlagsAndAttributes,
	HANDLE hTemplateFile)
{
	const HANDLE h = orig_CreateFileW(
		lpFileName, dwDesiredAccess, dwShareMode, lpSecurityAttributes,
		dwCreationDisposition, dwFlagsAndAttributes, hTemplateFile);
	if (h == INVALID_HANDLE_VALUE || lpFileName == nullptr) return h;

	std::string archive_lower;
	CacheFileKind kind = CacheFileKind::None;
	if (!parse_cache_windows_path(std::wstring_view(lpFileName), archive_lower, kind))
	{
		return h;
	}

	if (!lookup_archive(archive_lower))
	{
		return h;
	}

	TrackedHandle entry;
	entry.kind = kind;
	entry.archive_lower = std::move(archive_lower);
	entry.overlapped = (dwFlagsAndAttributes & FILE_FLAG_OVERLAPPED) != 0;
	entry.file_pointer = 0;

	AcquireSRWLockExclusive(&handles_lock);
	tracked_handles[h] = std::move(entry);
	tracked_handle_count.store(tracked_handles.size(), std::memory_order_release);
	ReleaseSRWLockExclusive(&handles_lock);
	return h;
}

BOOL WINAPI hook_CloseHandle(HANDLE hObject)
{
	if (tracked_handle_count.load(std::memory_order_acquire) > 0 && hObject != nullptr
		&& hObject != INVALID_HANDLE_VALUE)
	{
		bool present = false;
		AcquireSRWLockShared(&handles_lock);
		present = (tracked_handles.find(hObject) != tracked_handles.end());
		ReleaseSRWLockShared(&handles_lock);
		if (present)
		{
			AcquireSRWLockExclusive(&handles_lock);
			tracked_handles.erase(hObject);
			tracked_handle_count.store(tracked_handles.size(), std::memory_order_release);
			ReleaseSRWLockExclusive(&handles_lock);
		}
	}
	return orig_CloseHandle(hObject);
}

HANDLE WINAPI hook_CreateIoCompletionPort(
	HANDLE FileHandle,
	HANDLE ExistingCompletionPort,
	ULONG_PTR CompletionKey,
	DWORD NumberOfConcurrentThreads)
{
	const HANDLE iocp = orig_CreateIoCompletionPort(
		FileHandle, ExistingCompletionPort, CompletionKey, NumberOfConcurrentThreads);
	if (iocp != nullptr && FileHandle != INVALID_HANDLE_VALUE
		&& tracked_handle_count.load(std::memory_order_acquire) > 0)
	{
		bool present = false;
		AcquireSRWLockShared(&handles_lock);
		present = (tracked_handles.find(FileHandle) != tracked_handles.end());
		ReleaseSRWLockShared(&handles_lock);
		if (present)
		{
			AcquireSRWLockExclusive(&handles_lock);
			if (auto it = tracked_handles.find(FileHandle); it != tracked_handles.end())
			{
				it->second.iocp_handle = iocp;
				it->second.completion_key = CompletionKey;
			}
			ReleaseSRWLockExclusive(&handles_lock);
		}
	}
	return iocp;
}

BOOL WINAPI hook_GetFileSizeEx(HANDLE hFile, PLARGE_INTEGER lpFileSize)
{
	TrackedHandle entry;
	if (lpFileSize != nullptr && lookup_tracked_handle(hFile, entry))
	{
		if (const auto archive = lookup_archive(entry.archive_lower))
		{
			const std::uint64_t sz = (entry.kind == CacheFileKind::Toc)
				? static_cast<std::uint64_t>(archive->virtual_toc->size())
				: archive->virtual_cache_size;
			lpFileSize->QuadPart = static_cast<LONGLONG>(sz);
			SetLastError(ERROR_SUCCESS);
			return TRUE;
		}
	}
	return orig_GetFileSizeEx(hFile, lpFileSize);
}

BOOL WINAPI hook_GetFileInformationByHandle(
	HANDLE hFile,
	LPBY_HANDLE_FILE_INFORMATION lpFileInformation)
{
	const BOOL ok = orig_GetFileInformationByHandle(hFile, lpFileInformation);
	if (!ok || lpFileInformation == nullptr) return ok;

	TrackedHandle entry;
	if (lookup_tracked_handle(hFile, entry))
	{
		if (const auto archive = lookup_archive(entry.archive_lower))
		{
			const std::uint64_t sz = (entry.kind == CacheFileKind::Toc)
				? static_cast<std::uint64_t>(archive->virtual_toc->size())
				: archive->virtual_cache_size;
			lpFileInformation->nFileSizeLow = static_cast<DWORD>(sz & 0xFFFFFFFFull);
			lpFileInformation->nFileSizeHigh = static_cast<DWORD>(sz >> 32);
		}
	}
	return ok;
}

BOOL WINAPI hook_GetFileAttributesExW(
	LPCWSTR lpFileName,
	GET_FILEEX_INFO_LEVELS fInfoLevelId,
	LPVOID lpFileInformation)
{
	const BOOL ok = orig_GetFileAttributesExW(lpFileName, fInfoLevelId, lpFileInformation);
	if (!ok || fInfoLevelId != GetFileExInfoStandard
		|| lpFileName == nullptr || lpFileInformation == nullptr)
	{
		return ok;
	}

	std::string archive_lower;
	CacheFileKind kind = CacheFileKind::None;
	if (!parse_cache_windows_path(std::wstring_view(lpFileName), archive_lower, kind))
	{
		return ok;
	}
	if (const auto archive = lookup_archive(archive_lower))
	{
		const std::uint64_t sz = (kind == CacheFileKind::Toc)
			? static_cast<std::uint64_t>(archive->virtual_toc->size())
			: archive->virtual_cache_size;
		auto* info = static_cast<WIN32_FILE_ATTRIBUTE_DATA*>(lpFileInformation);
		info->nFileSizeLow = static_cast<DWORD>(sz & 0xFFFFFFFFull);
		info->nFileSizeHigh = static_cast<DWORD>(sz >> 32);
	}
	return ok;
}

BOOL WINAPI hook_SetFilePointerEx(
	HANDLE hFile,
	LARGE_INTEGER liDistanceToMove,
	PLARGE_INTEGER lpNewFilePointer,
	DWORD dwMoveMethod)
{
	TrackedHandle entry;
	if (!lookup_tracked_handle(hFile, entry))
	{
		return orig_SetFilePointerEx(hFile, liDistanceToMove, lpNewFilePointer, dwMoveMethod);
	}
	const auto archive = lookup_archive(entry.archive_lower);
	if (!archive)
	{
		return orig_SetFilePointerEx(hFile, liDistanceToMove, lpNewFilePointer, dwMoveMethod);
	}

	const std::uint64_t virtual_size = (entry.kind == CacheFileKind::Toc)
		? static_cast<std::uint64_t>(archive->virtual_toc->size())
		: archive->virtual_cache_size;

	std::int64_t base = 0;
	if (dwMoveMethod == FILE_BEGIN) base = 0;
	else if (dwMoveMethod == FILE_CURRENT) base = static_cast<std::int64_t>(entry.file_pointer);
	else if (dwMoveMethod == FILE_END) base = static_cast<std::int64_t>(virtual_size);
	else
	{
		SetLastError(ERROR_INVALID_PARAMETER);
		return FALSE;
	}

	const std::int64_t target = base + liDistanceToMove.QuadPart;
	if (target < 0)
	{
		SetLastError(ERROR_NEGATIVE_SEEK);
		return FALSE;
	}

	const std::uint64_t new_pos = static_cast<std::uint64_t>(target);
	AcquireSRWLockExclusive(&handles_lock);
	if (auto it = tracked_handles.find(hFile); it != tracked_handles.end())
	{
		it->second.file_pointer = new_pos;
	}
	ReleaseSRWLockExclusive(&handles_lock);

	if (entry.kind == CacheFileKind::Cache && new_pos <= archive->stock_cache_size)
	{
		LARGE_INTEGER sync_pos{};
		sync_pos.QuadPart = static_cast<LONGLONG>(new_pos);
		orig_SetFilePointerEx(hFile, sync_pos, nullptr, FILE_BEGIN);
	}
	if (lpNewFilePointer != nullptr)
	{
		lpNewFilePointer->QuadPart = static_cast<LONGLONG>(new_pos);
	}
	SetLastError(ERROR_SUCCESS);
	return TRUE;
}

BOOL handle_tracked_read(
	HANDLE hFile,
	LPVOID lpBuffer,
	DWORD nNumberOfBytesToRead,
	LPDWORD lpNumberOfBytesRead,
	LPOVERLAPPED lpOverlapped,
	LPOVERLAPPED_COMPLETION_ROUTINE lpCompletionRoutine,
	bool& handled)
{
	handled = false;
	TrackedHandle entry;
	if (!lookup_tracked_handle(hFile, entry)) return FALSE;
	const auto archive = lookup_archive(entry.archive_lower);
	if (!archive) return FALSE;

	const std::uint64_t read_offset = (lpOverlapped != nullptr)
		? ((static_cast<std::uint64_t>(lpOverlapped->OffsetHigh) << 32)
			| static_cast<std::uint64_t>(lpOverlapped->Offset))
		: entry.file_pointer;

	if (entry.kind == CacheFileKind::Toc)
	{
		handled = true;
		const auto& toc = *archive->virtual_toc;
		DWORD copied = 0;
		if (lpBuffer != nullptr && read_offset < toc.size() && nNumberOfBytesToRead > 0)
		{
			const std::size_t avail = toc.size() - static_cast<std::size_t>(read_offset);
			copied = static_cast<DWORD>((std::min)(
				static_cast<std::size_t>(nNumberOfBytesToRead), avail));
			std::memcpy(lpBuffer, toc.data() + read_offset, copied);
		}
		return complete_virtual_read(
			hFile, entry.overlapped, entry.iocp_handle, entry.completion_key,
			lpOverlapped, lpNumberOfBytesRead, lpCompletionRoutine, read_offset, copied);
	}

	// CacheFileKind::Cache
	const std::uint64_t req_end = read_offset + static_cast<std::uint64_t>(nNumberOfBytesToRead);

	// Hot fast path: 99.99% of stock reads lie strictly inside [0, stock_cache_size].
	if (req_end <= archive->stock_cache_size)
	{
		return FALSE; // handled == false -> caller passes straight through to OS ReadFile
	}

	handled = true;
	auto* dst = static_cast<std::uint8_t*>(lpBuffer);
	DWORD total_copied = 0;

	if (dst != nullptr && nNumberOfBytesToRead > 0 && read_offset < archive->virtual_cache_size)
	{
		const std::uint64_t clamped_end = (std::min)(req_end, archive->virtual_cache_size);
		const std::size_t total_len = static_cast<std::size_t>(clamped_end - read_offset);

		if (read_offset >= archive->stock_cache_size)
		{
			// Pure virtual overlay read.
			const std::size_t got = read_virtual_cache_region(
				archive->spans,
				archive->virtual_cache_size,
				read_offset,
				dst,
				total_len,
				[&](std::size_t payload_id) -> std::span<const std::uint8_t>
				{
					if (payload_id >= archive->payloads.size() || !archive->payloads[payload_id].bytes)
					{
						return {};
					}
					const auto& vec = *archive->payloads[payload_id].bytes;
					return std::span<const std::uint8_t>(vec.data(), vec.size());
				});
			total_copied = static_cast<DWORD>(got);
		}
		else
		{
			// Rare sector-aligned read straddling stock_cache_size:
			// fill [read_offset, stock_cache_size) from real file + [stock_cache_size, clamped_end) from virtual region.
			const std::size_t prefix_len = static_cast<std::size_t>(archive->stock_cache_size - read_offset);
			std::size_t prefix_got = 0;
			if (!read_stock_prefix_direct(archive->stock_cache_disk_path, read_offset, dst, prefix_len, prefix_got))
			{
				SetLastError(ERROR_READ_FAULT);
				return FALSE;
			}
			if (prefix_got < prefix_len)
			{
				std::memset(dst + prefix_got, 0, prefix_len - prefix_got);
			}
			const std::size_t suffix_len = total_len - prefix_len;
			const std::size_t suffix_got = read_virtual_cache_region(
				archive->spans,
				archive->virtual_cache_size,
				archive->stock_cache_size,
				dst + prefix_len,
				suffix_len,
				[&](std::size_t payload_id) -> std::span<const std::uint8_t>
				{
					if (payload_id >= archive->payloads.size() || !archive->payloads[payload_id].bytes)
					{
						return {};
					}
					const auto& vec = *archive->payloads[payload_id].bytes;
					return std::span<const std::uint8_t>(vec.data(), vec.size());
				});
			total_copied = static_cast<DWORD>(prefix_len + suffix_got);
		}
	}

	return complete_virtual_read(
		hFile, entry.overlapped, entry.iocp_handle, entry.completion_key,
		lpOverlapped, lpNumberOfBytesRead, lpCompletionRoutine, read_offset, total_copied);
}

BOOL WINAPI hook_ReadFile(
	HANDLE hFile,
	LPVOID lpBuffer,
	DWORD nNumberOfBytesToRead,
	LPDWORD lpNumberOfBytesRead,
	LPOVERLAPPED lpOverlapped)
{
	bool handled = false;
	const BOOL virtual_res = handle_tracked_read(
		hFile, lpBuffer, nNumberOfBytesToRead, lpNumberOfBytesRead, lpOverlapped, nullptr, handled);
	if (handled) return virtual_res;

	const BOOL ok = orig_ReadFile(hFile, lpBuffer, nNumberOfBytesToRead, lpNumberOfBytesRead, lpOverlapped);
	if (ok && lpOverlapped == nullptr && lpNumberOfBytesRead != nullptr
		&& tracked_handle_count.load(std::memory_order_acquire) > 0)
	{
		bool present = false;
		AcquireSRWLockShared(&handles_lock);
		present = (tracked_handles.find(hFile) != tracked_handles.end());
		ReleaseSRWLockShared(&handles_lock);
		if (present)
		{
			AcquireSRWLockExclusive(&handles_lock);
			if (auto it = tracked_handles.find(hFile); it != tracked_handles.end())
			{
				it->second.file_pointer += *lpNumberOfBytesRead;
			}
			ReleaseSRWLockExclusive(&handles_lock);
		}
	}
	return ok;
}

BOOL WINAPI hook_ReadFileEx(
	HANDLE hFile,
	LPVOID lpBuffer,
	DWORD nNumberOfBytesToRead,
	LPOVERLAPPED lpOverlapped,
	LPOVERLAPPED_COMPLETION_ROUTINE lpCompletionRoutine)
{
	bool handled = false;
	const BOOL virtual_res = handle_tracked_read(
		hFile, lpBuffer, nNumberOfBytesToRead, nullptr, lpOverlapped, lpCompletionRoutine, handled);
	if (handled) return virtual_res;
	return orig_ReadFileEx(hFile, lpBuffer, nNumberOfBytesToRead, lpOverlapped, lpCompletionRoutine);
}

bool patch_kernel32_iat_slots(std::vector<PatchedIatSlot>& patched_out)
{
	patched_out.clear();
	auto* base = reinterpret_cast<std::uint8_t*>(GetModuleHandleW(nullptr));
	if (base == nullptr) return false;

	const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
	if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
	const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
	if (nt->Signature != IMAGE_NT_SIGNATURE) return false;

	const auto& import_dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
	if (import_dir.VirtualAddress == 0 || import_dir.Size == 0) return false;

	struct DesiredHook
	{
		const char* name;
		void* detour;
		void** orig_storage;
		bool installed;
	};

	DesiredHook desired[] = {
		{ "CreateFileW", reinterpret_cast<void*>(&hook_CreateFileW), reinterpret_cast<void**>(&orig_CreateFileW), false },
		{ "CloseHandle", reinterpret_cast<void*>(&hook_CloseHandle), reinterpret_cast<void**>(&orig_CloseHandle), false },
		{ "GetFileSizeEx", reinterpret_cast<void*>(&hook_GetFileSizeEx), reinterpret_cast<void**>(&orig_GetFileSizeEx), false },
		{ "GetFileInformationByHandle", reinterpret_cast<void*>(&hook_GetFileInformationByHandle), reinterpret_cast<void**>(&orig_GetFileInformationByHandle), false },
		{ "GetFileAttributesExW", reinterpret_cast<void*>(&hook_GetFileAttributesExW), reinterpret_cast<void**>(&orig_GetFileAttributesExW), false },
		{ "SetFilePointerEx", reinterpret_cast<void*>(&hook_SetFilePointerEx), reinterpret_cast<void**>(&orig_SetFilePointerEx), false },
		{ "CreateIoCompletionPort", reinterpret_cast<void*>(&hook_CreateIoCompletionPort), reinterpret_cast<void**>(&orig_CreateIoCompletionPort), false },
		{ "ReadFile", reinterpret_cast<void*>(&hook_ReadFile), reinterpret_cast<void**>(&orig_ReadFile), false },
		{ "ReadFileEx", reinterpret_cast<void*>(&hook_ReadFileEx), reinterpret_cast<void**>(&orig_ReadFileEx), false },
	};

	auto rollback = [&]()
	{
		for (auto it = patched_out.rbegin(); it != patched_out.rend(); ++it)
		{
			DWORD old_prot = 0;
			if (VirtualProtect(it->slot, sizeof(void*), PAGE_READWRITE, &old_prot))
			{
				*it->slot = it->original;
				DWORD ignored = 0;
				VirtualProtect(it->slot, sizeof(void*), old_prot, &ignored);
			}
		}
		patched_out.clear();
	};

	const auto* desc = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + import_dir.VirtualAddress);
	for (; desc->Name != 0; ++desc)
	{
		const char* dll_name = reinterpret_cast<const char*>(base + desc->Name);
		if (!ascii_iequals(dll_name, "KERNEL32.dll")) continue;

		const auto* orig_thunk = reinterpret_cast<const IMAGE_THUNK_DATA64*>(
			base + (desc->OriginalFirstThunk ? desc->OriginalFirstThunk : desc->FirstThunk));
		auto* iat_thunk = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + desc->FirstThunk);

		for (; orig_thunk->u1.AddressOfData != 0; ++orig_thunk, ++iat_thunk)
		{
			if (IMAGE_SNAP_BY_ORDINAL64(orig_thunk->u1.Ordinal)) continue;
			const auto* imp = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + orig_thunk->u1.AddressOfData);
			const char* fn_name = reinterpret_cast<const char*>(imp->Name);

			for (auto& want : desired)
			{
				if (!want.installed && std::strcmp(fn_name, want.name) == 0)
				{
					void** slot = reinterpret_cast<void**>(&iat_thunk->u1.Function);
					void* old_fn = *slot;
					*want.orig_storage = old_fn;
					DWORD old_prot = 0;
					if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old_prot))
					{
						rollback();
						return false;
					}
					*slot = want.detour;
					DWORD ignored = 0;
					VirtualProtect(slot, sizeof(void*), old_prot, &ignored);
					patched_out.push_back(PatchedIatSlot{ slot, old_fn });
					want.installed = true;
					break;
				}
			}
		}
	}

	// Core mandatory slots: CreateFileW, CloseHandle, GetFileSizeEx, ReadFile.
	// Optional slots (e.g. ReadFileEx or GetFileAttributesExW) are hooked if imported.
	const bool core_ok = orig_CreateFileW != nullptr
		&& orig_CloseHandle != nullptr
		&& orig_GetFileSizeEx != nullptr
		&& orig_ReadFile != nullptr;
	if (!core_ok)
	{
		rollback();
		return false;
	}
	return true;
}

struct DiscoveredDiskAsset
{
	std::string archive_name;
	std::string archive_lower;
	std::string virtual_path;
	OverlayMode mode = OverlayMode::AddNew;
	std::filesystem::path disk_path;
};

using OodleLzDecompressFn = std::intptr_t(__cdecl*)(
	const void* comp_buf,
	std::size_t comp_len,
	void* raw_buf,
	std::size_t raw_len,
	int fuzz_safe,
	int check_crc,
	int verbosity,
	void* dec_buf_base,
	std::size_t dec_buf_size,
	const void* fp_callback,
	const void* callback_user_data,
	void* decoder_memory,
	std::size_t decoder_memory_size,
	int thread_phase);

OodleLzDecompressFn find_oodle_in_host_exe() noexcept
{
	const auto* base = reinterpret_cast<const std::uint8_t*>(GetModuleHandleW(nullptr));
	if (base == nullptr) return nullptr;
	const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
	if (dos->e_magic != IMAGE_DOS_SIGNATURE) return nullptr;
	const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
	if (nt->Signature != IMAGE_NT_SIGNATURE) return nullptr;

	// Exact unique 64-byte prologue of statically linked OodleLZ_Decompress in Warframe.x64.exe (U45.0.1 @ 0x1F4A650).
	// Bytes [36..39] are the RIP-relative security cookie displacement (wildcarded).
	static constexpr std::array<std::uint8_t, 64> kPat = {
		0x40, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41,
		0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x81, 0xEC,
		0xC8, 0x00, 0x00, 0x00, 0x48, 0x8D, 0x6C, 0x24,
		0x60, 0x48, 0xC7, 0x45, 0x40, 0xFE, 0xFF, 0xFF,
		0xFF, 0x48, 0x8B, 0x05, 0x00, 0x00, 0x00, 0x00,
		0x48, 0x33, 0xC5, 0x48, 0x89, 0x45, 0x58, 0x4C,
		0x89, 0x4D, 0x18, 0x49, 0x8B, 0xD8, 0x48, 0x89,
		0x5D, 0x30, 0x48, 0x8B, 0xF2, 0x48, 0x89, 0x55,
	};

	const auto* sec = IMAGE_FIRST_SECTION(nt);
	const std::uint8_t* found = nullptr;
	std::size_t hits = 0;

	for (WORD s = 0; s < nt->FileHeader.NumberOfSections; ++s, ++sec)
	{
		if ((sec->Characteristics & IMAGE_SCN_MEM_EXECUTE) == 0) continue;
		const std::size_t sec_size = sec->Misc.VirtualSize ? sec->Misc.VirtualSize : sec->SizeOfRawData;
		if (sec_size < kPat.size()) continue;
		const std::uint8_t* p = base + sec->VirtualAddress;
		const std::size_t limit = sec_size - kPat.size();
		for (std::size_t i = 0; i <= limit; ++i)
		{
			if (p[i] != kPat[0] || p[i + 1] != kPat[1] || p[i + 15] != kPat[15]) continue;
			bool ok = true;
			for (std::size_t j = 0; j < kPat.size(); ++j)
			{
				if (j >= 36 && j < 40) continue;
				if (p[i + j] != kPat[j])
				{
					ok = false;
					break;
				}
			}
			if (ok)
			{
				found = p + i;
				++hits;
				if (hits > 1) return nullptr; // Fail closed on ambiguity.
			}
		}
	}
	return (hits == 1)
		? reinterpret_cast<OodleLzDecompressFn>(reinterpret_cast<std::uintptr_t>(found))
		: nullptr;
}

OodleLzDecompressFn resolve_oodle_decompress(
	const std::filesystem::path& exe_dir,
	HMODULE& fallback_dll_out)
{
	fallback_dll_out = nullptr;
	if (auto fn = find_oodle_in_host_exe())
	{
		return fn;
	}

	const std::filesystem::path candidates[] = {
		exe_dir / L"OpenWF" / L"oo2core_9.dll",
		exe_dir / L"OpenWF" / L"oo2core_9_win64.dll",
		exe_dir / L"oo2core_9.dll",
		exe_dir / L"oo2core_9_win64.dll",
		exe_dir / L"Tools" / L"Oodle" / L"x64" / L"final" / L"oo2core_9_win64.dll",
	};
	for (const auto& path : candidates)
	{
		std::error_code ec;
		if (!std::filesystem::is_regular_file(path, ec) || ec) continue;
		HMODULE dll = LoadLibraryW(path.c_str());
		if (dll == nullptr) continue;
		auto* sym = reinterpret_cast<OodleLzDecompressFn>(GetProcAddress(dll, "OodleLZ_Decompress"));
		if (sym != nullptr)
		{
			fallback_dll_out = dll;
			return sym;
		}
		FreeLibrary(dll);
	}
	return nullptr;
}

void scan_custom_type_files(
	const std::filesystem::path& content_root,
	std::vector<packages_merge::CustomTypeSpec>& types_out)
{
	types_out.clear();
	std::error_code ec;
	if (!std::filesystem::is_directory(content_root, ec) || ec) return;

	for (std::filesystem::directory_iterator top_it(content_root, ec), top_end;
		!ec && top_it != top_end; top_it.increment(ec))
	{
		if (!top_it->is_directory(ec) || ec) continue;
		const std::string top_name = top_it->path().filename().string();
		if (top_name.empty()
			|| is_openwf_cdn_bucket_name(top_name)
			|| ascii_iequals(top_name, content_packages::kPackagesDirName))
		{
			continue;
		}

		std::error_code rec_ec;
		for (std::filesystem::recursive_directory_iterator file_it(top_it->path(), rec_ec), rec_end;
			!rec_ec && file_it != rec_end; file_it.increment(rec_ec))
		{
			if (!file_it->is_regular_file(rec_ec) || rec_ec) continue;
			std::error_code rel_ec;
			const auto rel = std::filesystem::relative(file_it->path(), content_root, rel_ec);
			if (rel_ec || rel.empty()) continue;
			const std::string rel_str = rel.generic_string();
			if (!packages_merge::has_type_extension(rel_str)) continue;

			std::string type_path;
			if (!packages_merge::normalize_custom_type_path(rel_str, type_path))
			{
				config::error("RENOVICE content overlay skipped invalid .type path: " + rel_str);
				continue;
			}

			std::vector<std::uint8_t> raw_bytes;
			if (!read_file_bytes(file_it->path(), raw_bytes))
			{
				config::error("RENOVICE content overlay failed reading .type file: " + file_it->path().string());
				continue;
			}
			const std::string_view text_sv(
				reinterpret_cast<const char*>(raw_bytes.data()), raw_bytes.size());

			packages_merge::CustomTypeSpec spec;
			std::string err;
			if (!packages_merge::parse_custom_type_file(type_path, text_sv, spec, err))
			{
				config::error("RENOVICE content overlay rejected .type file (" + rel_str + "): " + err);
				continue;
			}
			types_out.push_back(std::move(spec));
		}
	}
}

void scan_overlay_root(
	const std::filesystem::path& overlay_root,
	const std::filesystem::path& cache_windows_dir,
	OverlayMode mode,
	std::unordered_map<std::string, std::vector<DiscoveredDiskAsset>>& by_archive)
{
	std::error_code ec;
	if (!std::filesystem::is_directory(overlay_root, ec) || ec) return;

	for (std::filesystem::directory_iterator arch_it(overlay_root, ec), end; !ec && arch_it != end; arch_it.increment(ec))
	{
		if (!arch_it->is_directory(ec) || ec) continue;
		const std::string arch_name = arch_it->path().filename().string();
		if (arch_name.empty()) continue;

		// Preserve OpenWF's existing HTTP CDN buckets and Content/Packages folders.
		if (mode == OverlayMode::AddNew
			&& (is_openwf_cdn_bucket_name(arch_name)
				|| ascii_iequals(arch_name, content_packages::kPackagesDirName)))
		{
			continue;
		}

		// Only admit directories matching a real Cache.Windows/<Archive>.{toc,cache} pair.
		const auto stock_toc = cache_windows_dir / (arch_name + ".toc");
		const auto stock_cache = cache_windows_dir / (arch_name + ".cache");
		if (!std::filesystem::is_regular_file(stock_toc, ec) || ec
			|| !std::filesystem::is_regular_file(stock_cache, ec) || ec)
		{
			continue;
		}

		const std::string arch_lower = ascii_lower_copy(arch_name);
		const auto arch_root = arch_it->path();

		std::error_code rec_ec;
		for (std::filesystem::recursive_directory_iterator file_it(arch_root, rec_ec), rec_end;
			!rec_ec && file_it != rec_end; file_it.increment(rec_ec))
		{
			if (!file_it->is_regular_file(rec_ec) || rec_ec) continue;
			std::error_code rel_ec;
			const auto rel = std::filesystem::relative(file_it->path(), arch_root, rel_ec);
			if (rel_ec || rel.empty()) continue;
			const std::string rel_str = rel.generic_string();

			// Standalone .type files under OpenWF/Content/ are merged into virtual /Packages.bin,
			// never injected as raw TOC entries.
			if (mode == OverlayMode::AddNew && packages_merge::has_type_extension(rel_str))
			{
				continue;
			}

			std::string canonical;
			if (!normalize_virtual_asset_path(rel_str, canonical))
			{
				config::info("RENOVICE content overlay skipped invalid virtual path: " + rel_str);
				continue;
			}
			by_archive[arch_lower].push_back(DiscoveredDiskAsset{
				arch_name,
				arch_lower,
				std::move(canonical),
				mode,
				file_it->path(),
			});
		}
	}
}

void scan_package_archive_lane(
	const std::filesystem::path& pkg_root,
	const std::filesystem::path& lane_root,
	const std::filesystem::path& cache_windows_dir,
	const content_packages::ContentPackageManifest& manifest,
	OverlayMode mode,
	std::unordered_map<std::string, std::vector<DiscoveredDiskAsset>>& by_archive,
	std::size_t& added_assets_count)
{
	std::error_code ec;
	if (!std::filesystem::is_directory(lane_root, ec) || ec) return;

	for (std::filesystem::directory_iterator arch_it(lane_root, ec), end;
		!ec && arch_it != end; arch_it.increment(ec))
	{
		if (!arch_it->is_directory(ec) || ec) continue;
		const std::string arch_name = arch_it->path().filename().string();
		if (arch_name.empty()) continue;

		const auto stock_toc = cache_windows_dir / (arch_name + ".toc");
		const auto stock_cache = cache_windows_dir / (arch_name + ".cache");
		if (!std::filesystem::is_regular_file(stock_toc, ec) || ec
			|| !std::filesystem::is_regular_file(stock_cache, ec) || ec)
		{
			continue;
		}

		const std::string arch_lower = ascii_lower_copy(arch_name);
		const auto arch_root = arch_it->path();

		std::error_code rec_ec;
		for (std::filesystem::recursive_directory_iterator file_it(arch_root, rec_ec), rec_end;
			!rec_ec && file_it != rec_end; file_it.increment(rec_ec))
		{
			if (!file_it->is_regular_file(rec_ec) || rec_ec) continue;
			std::error_code rel_ec;
			const auto rel_arch = std::filesystem::relative(file_it->path(), arch_root, rel_ec);
			if (rel_ec || rel_arch.empty()) continue;
			const std::string rel_arch_str = rel_arch.generic_string();
			if (mode == OverlayMode::AddNew && packages_merge::has_type_extension(rel_arch_str))
			{
				continue;
			}

			const auto rel_pkg = std::filesystem::relative(file_it->path(), pkg_root, rel_ec);
			if (rel_ec || rel_pkg.empty()) continue;
			if (!content_packages::is_package_member_enabled(manifest, rel_pkg.generic_string()))
			{
				continue;
			}

			std::string canonical;
			if (!normalize_virtual_asset_path(rel_arch_str, canonical))
			{
				config::info("RENOVICE content package skipped invalid virtual path: " + rel_arch_str);
				continue;
			}
			by_archive[arch_lower].push_back(DiscoveredDiskAsset{
				arch_name,
				arch_lower,
				std::move(canonical),
				mode,
				file_it->path(),
			});
			++added_assets_count;
		}
	}
}

void scan_content_packages(
	const std::filesystem::path& packages_root,
	const std::filesystem::path& cache_windows_dir,
	std::unordered_map<std::string, std::vector<DiscoveredDiskAsset>>& by_archive,
	std::vector<packages_merge::CustomTypeSpec>& custom_types_out)
{
	std::error_code ec;
	if (!std::filesystem::is_directory(packages_root, ec) || ec) return;

	std::vector<std::filesystem::path> pkg_dirs;
	for (std::filesystem::directory_iterator it(packages_root, ec), end;
		!ec && it != end; it.increment(ec))
	{
		if (!it->is_directory(ec) || ec) continue;
		const std::string folder_name = it->path().filename().string();
		if (!content_packages::is_valid_package_folder_name(folder_name))
		{
			config::error("RENOVICE content package skipped invalid folder name: " + folder_name);
			continue;
		}
		pkg_dirs.push_back(it->path());
	}

	std::sort(pkg_dirs.begin(), pkg_dirs.end(), [](const auto& a, const auto& b)
	{
		return content_packages::package_folder_order_less(
			a.filename().string(), b.filename().string());
	});

	for (const auto& pkg_dir : pkg_dirs)
	{
		const std::string folder_name = pkg_dir.filename().string();
		content_packages::ContentPackageManifest manifest;
		manifest.id = ascii_lower_copy(folder_name);
		manifest.name = folder_name;
		manifest.enabled = true;

		const auto manifest_path = pkg_dir / content_packages::kManifestFileName;
		std::error_code m_ec;
		if (std::filesystem::is_regular_file(manifest_path, m_ec) && !m_ec)
		{
			std::vector<std::uint8_t> raw_json;
			if (!read_file_bytes(manifest_path, raw_json))
			{
				config::error("RENOVICE content package failed reading manifest: " + manifest_path.string());
				continue;
			}
			std::string parse_err;
			const std::string_view json_sv(
				reinterpret_cast<const char*>(raw_json.data()), raw_json.size());
			if (!content_packages::parse_content_package_manifest(folder_name, json_sv, manifest, parse_err))
			{
				config::error("RENOVICE content package rejected (" + folder_name + "): " + parse_err);
				continue;
			}
		}

		if (!manifest.enabled)
		{
			config::info("RENOVICE content package disabled: " + manifest.name);
			continue;
		}

		std::size_t added_assets = 0;
		std::size_t added_types = 0;

		// 1. Scan assets/<Archive>/... and direct <Archive>/... at package root (AddNew).
		scan_package_archive_lane(
			pkg_dir, pkg_dir / L"assets", cache_windows_dir, manifest,
			OverlayMode::AddNew, by_archive, added_assets);
		scan_package_archive_lane(
			pkg_dir, pkg_dir, cache_windows_dir, manifest,
			OverlayMode::AddNew, by_archive, added_assets);

		// 2. Scan replacements/<Archive>/... (ReplaceExisting).
		scan_package_archive_lane(
			pkg_dir, pkg_dir / L"replacements", cache_windows_dir, manifest,
			OverlayMode::ReplaceExisting, by_archive, added_assets);

		// 3. Scan *.type files inside the package (types/..., assets/..., or direct Lotus/...).
		std::error_code rec_ec;
		for (std::filesystem::recursive_directory_iterator file_it(pkg_dir, rec_ec), rec_end;
			!rec_ec && file_it != rec_end; file_it.increment(rec_ec))
		{
			if (!file_it->is_regular_file(rec_ec) || rec_ec) continue;
			std::error_code rel_ec;
			const auto rel_pkg = std::filesystem::relative(file_it->path(), pkg_dir, rel_ec);
			if (rel_ec || rel_pkg.empty()) continue;
			const std::string rel_pkg_str = rel_pkg.generic_string();
			if (!packages_merge::has_type_extension(rel_pkg_str)) continue;

			// Strip optional leading "types/" or "assets/" lane prefix before normalizing virtual type path.
			std::string_view type_rel_sv = rel_pkg_str;
			constexpr std::string_view kTypesPrefix = "types/";
			constexpr std::string_view kAssetsPrefix = "assets/";
			if (type_rel_sv.size() > kTypesPrefix.size()
				&& ascii_iequals(type_rel_sv.substr(0, kTypesPrefix.size()), kTypesPrefix))
			{
				type_rel_sv.remove_prefix(kTypesPrefix.size());
			}
			else if (type_rel_sv.size() > kAssetsPrefix.size()
				&& ascii_iequals(type_rel_sv.substr(0, kAssetsPrefix.size()), kAssetsPrefix))
			{
				type_rel_sv.remove_prefix(kAssetsPrefix.size());
			}

			std::string type_path;
			if (!packages_merge::normalize_custom_type_path(type_rel_sv, type_path))
			{
				config::error("RENOVICE content package (" + manifest.name
					+ ") skipped invalid .type path: " + rel_pkg_str);
				continue;
			}
			if (!content_packages::is_package_member_enabled(manifest, rel_pkg_str, type_path))
			{
				continue;
			}

			std::vector<std::uint8_t> raw_bytes;
			if (!read_file_bytes(file_it->path(), raw_bytes))
			{
				config::error("RENOVICE content package (" + manifest.name
					+ ") failed reading .type file: " + file_it->path().string());
				continue;
			}
			packages_merge::CustomTypeSpec spec;
			std::string type_err;
			const std::string_view text_sv(
				reinterpret_cast<const char*>(raw_bytes.data()), raw_bytes.size());
			if (!packages_merge::parse_custom_type_file(type_path, text_sv, spec, type_err))
			{
				config::error("RENOVICE content package (" + manifest.name
					+ ") rejected .type (" + rel_pkg_str + "): " + type_err);
				continue;
			}
			custom_types_out.push_back(std::move(spec));
			++added_types;
		}

		std::size_t enabled_parts = 0;
		for (const auto& p : manifest.parts)
		{
			if (p.enabled) ++enabled_parts;
		}
		config::info("RENOVICE content package staged: " + manifest.name
			+ (manifest.target.empty() ? "" : (" [" + manifest.target + "]"))
			+ " assets=" + std::to_string(added_assets)
			+ " types=" + std::to_string(added_types)
			+ " parts=" + std::to_string(enabled_parts) + "/" + std::to_string(manifest.parts.size()));
	}
}
} // namespace

InitialiseResult initialise()
{
	const auto exe_dir = executable_directory();
	const auto cache_windows = exe_dir / L"Cache.Windows";
	std::error_code ec;
	if (!std::filesystem::is_directory(cache_windows, ec) || ec)
	{
		return InitialiseResult::Disabled;
	}

	std::unordered_map<std::string, std::vector<DiscoveredDiskAsset>> discovered;
	const auto content_root = exe_dir / L"OpenWF" / L"Content";
	scan_overlay_root(content_root, cache_windows, OverlayMode::AddNew, discovered);
	scan_overlay_root(exe_dir / L"OpenWF" / L"ContentReplacements", cache_windows, OverlayMode::ReplaceExisting, discovered);

	std::vector<packages_merge::CustomTypeSpec> custom_types;
	scan_custom_type_files(content_root, custom_types);
	scan_content_packages(
		content_root / content_packages::kPackagesDirName,
		cache_windows,
		discovered,
		custom_types);

	if (discovered.empty() && custom_types.empty())
	{
		config::verbose("RENOVICE content overlay disabled: no files in OpenWF/Content or OpenWF/ContentReplacements");
		return InitialiseResult::Disabled;
	}

	if (!custom_types.empty() && discovered.find("h.misc") == discovered.end())
	{
		std::error_code hm_ec;
		if (std::filesystem::is_regular_file(cache_windows / L"H.Misc.toc", hm_ec) && !hm_ec
			&& std::filesystem::is_regular_file(cache_windows / L"H.Misc.cache", hm_ec) && !hm_ec)
		{
			discovered.emplace("h.misc", std::vector<DiscoveredDiskAsset>{});
		}
		else
		{
			config::error("RENOVICE content overlay cannot merge .type files: Cache.Windows/H.Misc.{toc,cache} missing");
			custom_types.clear();
		}
	}

	auto snapshot = std::make_shared<Snapshot>();
	for (auto& [arch_lower, assets] : discovered)
	{
		const bool is_h_misc_merge = (arch_lower == "h.misc" && !custom_types.empty());
		if (assets.empty() && !is_h_misc_merge) continue;
		const std::string arch_name = assets.empty() ? std::string("H.Misc") : assets.front().archive_name;
		const auto stock_toc_path = cache_windows / (arch_name + ".toc");
		const auto stock_cache_path = cache_windows / (arch_name + ".cache");

		std::vector<std::uint8_t> stock_toc_bytes;
		if (!read_file_bytes(stock_toc_path, stock_toc_bytes))
		{
			config::error("RENOVICE content overlay failed reading stock TOC: " + arch_name + ".toc");
			continue;
		}
		std::error_code sz_ec;
		const auto stock_cache_size = std::filesystem::file_size(stock_cache_path, sz_ec);
		if (sz_ec)
		{
			config::error("RENOVICE content overlay failed sizing stock cache: " + arch_name + ".cache");
			continue;
		}

		std::vector<PayloadEntry> payloads;
		std::vector<OverlayRequest> requests;
		payloads.reserve(assets.size() + (is_h_misc_merge ? 1u : 0u));
		requests.reserve(assets.size() + (is_h_misc_merge ? 1u : 0u));

		bool has_explicit_packages_bin = false;
		for (const auto& asset : assets)
		{
			std::vector<std::uint8_t> file_bytes;
			if (!read_file_bytes(asset.disk_path, file_bytes))
			{
				config::error("RENOVICE content overlay failed reading asset: " + asset.disk_path.string());
				continue;
			}
			if (ascii_iequals(asset.virtual_path, "/Packages.bin"))
			{
				has_explicit_packages_bin = true;
			}
			const std::size_t pid = payloads.size();
			const std::uint32_t sz = static_cast<std::uint32_t>(file_bytes.size());
			payloads.push_back(PayloadEntry{
				asset.disk_path,
				std::make_shared<const std::vector<std::uint8_t>>(std::move(file_bytes)),
			});
			requests.push_back(OverlayRequest{
				asset.virtual_path,
				asset.mode,
				sz,
				pid,
			});
		}

		if (is_h_misc_merge && !has_explicit_packages_bin)
		{
			packages_merge::StockTocEntryInfo pkg_info;
			std::string pkg_err;
			if (!packages_merge::find_live_stock_toc_entry(stock_toc_bytes, "/Packages.bin", pkg_info, pkg_err))
			{
				config::error("RENOVICE Packages.bin merger failed locating stock /Packages.bin: " + pkg_err);
			}
			else
			{
				std::vector<std::uint8_t> comp_blob(pkg_info.comp_len);
				std::size_t got_comp = 0;
				if (!read_stock_prefix_direct(
					stock_cache_path, pkg_info.cache_offset, comp_blob.data(), comp_blob.size(), got_comp)
					|| got_comp != comp_blob.size())
				{
					config::error("RENOVICE Packages.bin merger failed reading stock /Packages.bin from H.Misc.cache");
				}
				else
				{
					HMODULE fallback_oodle_dll = nullptr;
					const OodleLzDecompressFn oodle_fn = resolve_oodle_decompress(exe_dir, fallback_oodle_dll);
					std::vector<std::uint8_t> stock_packages;
					const bool dec_ok = packages_merge::decompress_cache_blob(
						comp_blob,
						pkg_info.raw_len,
						stock_packages,
						[&](const std::uint8_t* src, std::size_t src_len, std::uint8_t* dst, std::size_t dst_len) -> bool
						{
							if (oodle_fn == nullptr) return false;
							const std::intptr_t res = oodle_fn(
								src, src_len, dst, dst_len,
								1, 0, 0,
								nullptr, 0,
								nullptr, nullptr,
								nullptr, 0,
								3); // OodleLZ_Decode_Unthreaded (matches Warframe.x64.exe @ 0x7A1620)
							return res >= 0 && static_cast<std::size_t>(res) == dst_len;
						},
						pkg_err);
					if (fallback_oodle_dll != nullptr)
					{
						FreeLibrary(fallback_oodle_dll);
					}

					if (!dec_ok)
					{
						config::error("RENOVICE Packages.bin merger failed decompressing stock /Packages.bin: "
							+ pkg_err + (oodle_fn == nullptr ? " (OodleLZ_Decompress not resolved)" : ""));
					}
					else
					{
						std::vector<std::uint8_t> merged_packages;
						packages_merge::MergeReport report;
						if (!packages_merge::merge_custom_types_into_packages_bin(
							stock_packages, custom_types, merged_packages, report, pkg_err))
						{
							config::error("RENOVICE Packages.bin merger failed closed: " + pkg_err);
						}
						else if (merged_packages.size() > static_cast<std::size_t>(INT32_MAX))
						{
							config::error("RENOVICE Packages.bin merger output exceeds 2 GiB TOC limit");
						}
						else
						{
							const std::size_t pid = payloads.size();
							const std::uint32_t merged_sz = static_cast<std::uint32_t>(merged_packages.size());
							payloads.push_back(PayloadEntry{
								std::filesystem::path{}, // in-memory synthesized payload
								std::make_shared<const std::vector<std::uint8_t>>(std::move(merged_packages)),
							});
							requests.push_back(OverlayRequest{
								"/Packages.bin",
								OverlayMode::ReplaceExisting,
								merged_sz,
								pid,
							});
							config::info("RENOVICE Packages.bin merger staged custom types="
								+ std::to_string(report.added_type_count)
								+ " dirs=+" + std::to_string(report.added_dir_block_count)
								+ " texts=+" + std::to_string(report.added_text_count)
								+ " (" + std::to_string(stock_packages.size())
								+ " -> " + std::to_string(merged_sz) + " bytes)");
						}
					}
				}
			}
		}

		if (requests.empty()) continue;

		auto built = build_virtual_archive_image(stock_toc_bytes, stock_cache_size, requests);
		if (!built.ok)
		{
			config::error("RENOVICE content overlay rejected archive " + arch_name + ": " + built.error);
			continue;
		}
		for (const auto& missing : built.image.skipped_missing_replacements)
		{
			config::info("RENOVICE content overlay skipped ContentReplacements entry not in stock "
				+ arch_name + " (use OpenWF/Content for new assets): " + missing);
		}
		if (built.image.spans.empty())
		{
			continue;
		}

		auto state = std::make_shared<ArchiveState>();
		state->archive_name = arch_name;
		state->archive_lower = arch_lower;
		state->stock_cache_disk_path = stock_cache_path;
		state->stock_cache_size = built.image.stock_cache_size;
		state->virtual_cache_size = built.image.virtual_cache_size;
		state->virtual_toc = std::make_shared<const std::vector<std::uint8_t>>(std::move(built.image.virtual_toc));
		state->spans = std::move(built.image.spans);
		state->payloads = std::move(payloads);

		snapshot->total_entries += state->spans.size();
		config::info("RENOVICE content overlay staged archive=" + arch_name
			+ " replaced=" + std::to_string(built.image.replaced_count)
			+ " added=" + std::to_string(built.image.added_count)
			+ " added_dirs=" + std::to_string(built.image.added_dir_count));
		snapshot->archives.emplace(arch_lower, std::move(state));
	}

	if (snapshot->archives.empty())
	{
		return InitialiseResult::Disabled;
	}

	active_snapshot.store(snapshot, std::memory_order_release);

	std::vector<PatchedIatSlot> patched;
	if (!patch_kernel32_iat_slots(patched))
	{
		active_snapshot.store(std::make_shared<Snapshot>(), std::memory_order_release);
		config::error("RENOVICE content overlay failed closed: KERNEL32 IAT hook installation failed");
		return InitialiseResult::Failed;
	}

	hooks_installed.store(true, std::memory_order_release);
	config::info("RENOVICE content overlay enabled: archives=" + std::to_string(snapshot->archives.size())
		+ " entries=" + std::to_string(snapshot->total_entries));
	return InitialiseResult::Enabled;
}

void reload_live_entries()
{
	if (!hooks_installed.load(std::memory_order_acquire)) return;
	const auto prev = active_snapshot.load(std::memory_order_acquire);
	if (!prev || prev->archives.empty()) return;

	auto next = std::make_shared<Snapshot>();
	next->total_entries = prev->total_entries;

	std::size_t refreshed = 0;
	std::size_t resized_needs_restart = 0;

	for (const auto& [arch_lower, prev_arch] : prev->archives)
	{
		auto updated = std::make_shared<ArchiveState>(*prev_arch);
		for (const auto& span : updated->spans)
		{
			if (span.payload_id >= updated->payloads.size()) continue;
			auto& payload = updated->payloads[span.payload_id];
			if (payload.disk_path.empty()) continue; // synthesized virtual /Packages.bin (requires restart)
			std::vector<std::uint8_t> fresh;
			if (!read_file_bytes(payload.disk_path, fresh)) continue;

			if (fresh.size() != span.payload_size)
			{
				++resized_needs_restart;
				continue;
			}
			if (!payload.bytes || *payload.bytes != fresh)
			{
				payload.bytes = std::make_shared<const std::vector<std::uint8_t>>(std::move(fresh));
				++refreshed;
			}
		}
		next->archives.emplace(arch_lower, std::move(updated));
	}

	if (refreshed > 0)
	{
		active_snapshot.store(std::move(next), std::memory_order_release);
	}
	if (refreshed > 0 || resized_needs_restart > 0)
	{
		config::info("RENOVICE content overlay F9 reload: refreshed=" + std::to_string(refreshed)
			+ " resized_requires_restart=" + std::to_string(resized_needs_restart));
	}
}

std::size_t active_archive_count() noexcept
{
	const auto snap = active_snapshot.load(std::memory_order_acquire);
	return snap ? snap->archives.size() : 0;
}

std::size_t active_entry_count() noexcept
{
	const auto snap = active_snapshot.load(std::memory_order_acquire);
	return snap ? snap->total_entries : 0;
}
}
