/*
 * obs-gstreamer. OBS Studio plugin.
 * Copyright (C) 2018-2021 Florian Zwoch <fzwoch@gmail.com>
 *
 * This file is part of obs-gstreamer.
 *
 * obs-gstreamer is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 2 of the License, or
 * (at your option) any later version.
 *
 * obs-gstreamer is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with obs-gstreamer. If not, see <http://www.gnu.org/licenses/>.
 */

/*
 * OBS 32.2 and newer intentionally exclude PATH from their DLL search path.
 * This bootstrap has no GStreamer imports, so OBS can load it first. It adds
 * the installed GStreamer bin directory to the process' explicit user DLL
 * directories and only then loads the GStreamer-linked implementation.
 */

#define WIN32_LEAN_AND_MEAN
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0602
#endif
#include <windows.h>
#include <winreg.h>

#include <obs/obs-module.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

#include "windows-bootstrap-abi.h"

#define OBS_GSTREAMER_CORE_FILE L"obs-gstreamer-core.bin"
#define OBS_GSTREAMER_CORE_FILE_A "obs-gstreamer-core.bin"
#define OBS_GSTREAMER_BIN_ENV L"OBS_GSTREAMER_BIN"
#define GSTREAMER_ROOT_ENV L"GSTREAMER_1_0_ROOT_MINGW_X86_64"
#define PATH_BUFFER_SIZE 32768

typedef void (*core_set_pointer_t)(obs_module_t *module);
typedef bool (*core_load_t)(void);
typedef void (*core_unload_t)(void);
typedef uint32_t (*core_ver_t)(void);
typedef uint32_t (*core_abi_t)(void);
typedef void (*blogva_t)(int log_level, const char *format, va_list args);

static HMODULE core_module;
static core_unload_t core_unload;
static DLL_DIRECTORY_COOKIE gstreamer_directory_cookie;
static HMODULE gstreamer_modules[7];

static const wchar_t *gstreamer_module_names[] = {
	L"libglib-2.0-0.dll",      L"libgobject-2.0-0.dll", L"libgstapp-1.0-0.dll",
	L"libgstaudio-1.0-0.dll",  L"libgstnet-1.0-0.dll",  L"libgstreamer-1.0-0.dll",
	L"libgstvideo-1.0-0.dll",
};

static void loader_blog(int log_level, const char *format, ...)
{
	static blogva_t blogva_function;
	static bool resolved;
	char debug_message[1024];
	va_list args;

	if (!resolved) {
		HMODULE obs_module = GetModuleHandleW(L"obs.dll");
		if (obs_module)
			blogva_function = (blogva_t)(void *)GetProcAddress(obs_module, "blogva");
		resolved = true;
	}

	va_start(args, format);
	if (blogva_function) {
		blogva_function(log_level, format, args);
	} else {
		vsnprintf(debug_message, sizeof(debug_message), format, args);
		OutputDebugStringA("[obs-gstreamer] ");
		OutputDebugStringA(debug_message);
		OutputDebugStringA("\n");
	}
	va_end(args);
}

static void log_windows_error(const char *operation, DWORD error);

OBS_DECLARE_MODULE()
OBS_MODULE_AUTHOR("Florian Zwoch and contributors")

const char *obs_module_name(void)
{
	return "GStreamer";
}

const char *obs_module_description(void)
{
	return "Use GStreamer pipelines as OBS sources, filters, encoders, and outputs";
}

static bool copy_path(wchar_t *destination, size_t destination_size, const wchar_t *source)
{
	size_t source_length = wcslen(source);

	if (source_length >= destination_size)
		return false;

	memcpy(destination, source, (source_length + 1) * sizeof(wchar_t));
	return true;
}

static bool join_path(wchar_t *destination, size_t destination_size, const wchar_t *base, const wchar_t *leaf)
{
	size_t base_length = wcslen(base);
	size_t leaf_length = wcslen(leaf);
	bool needs_separator = base_length > 0 && base[base_length - 1] != L'\\' && base[base_length - 1] != L'/';
	size_t required_length = base_length + (needs_separator ? 1 : 0) + leaf_length;

	if (required_length >= destination_size)
		return false;

	memcpy(destination, base, base_length * sizeof(wchar_t));
	if (needs_separator)
		destination[base_length++] = L'\\';
	memcpy(destination + base_length, leaf, (leaf_length + 1) * sizeof(wchar_t));
	return true;
}

static bool runtime_exists(const wchar_t *bin_path)
{
	wchar_t module_path[PATH_BUFFER_SIZE];

	for (size_t i = 0; i < sizeof(gstreamer_module_names) / sizeof(gstreamer_module_names[0]); i++) {
		if (!join_path(module_path, PATH_BUFFER_SIZE, bin_path, gstreamer_module_names[i]))
			return false;

		DWORD attributes = GetFileAttributesW(module_path);
		if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY))
			return false;
	}

	return true;
}

static bool normalize_runtime_bin(const wchar_t *candidate, wchar_t *bin_path, size_t bin_path_size)
{
	wchar_t full_path[PATH_BUFFER_SIZE];
	DWORD length;

	if (!candidate || !*candidate)
		return false;

	if (!(((candidate[0] >= L'A' && candidate[0] <= L'Z') ||
	       (candidate[0] >= L'a' && candidate[0] <= L'z')) &&
	      candidate[1] == L':' && (candidate[2] == L'\\' || candidate[2] == L'/')))
		return false;

	length = GetFullPathNameW(candidate, PATH_BUFFER_SIZE, full_path, NULL);
	if (!length || length >= PATH_BUFFER_SIZE || !runtime_exists(full_path))
		return false;

	return copy_path(bin_path, bin_path_size, full_path);
}

static bool try_runtime_root(const wchar_t *root_path, wchar_t *bin_path, size_t bin_path_size)
{
	wchar_t candidate[PATH_BUFFER_SIZE];

	if (normalize_runtime_bin(root_path, bin_path, bin_path_size))
		return true;

	if (!join_path(candidate, PATH_BUFFER_SIZE, root_path, L"bin"))
		return false;

	return normalize_runtime_bin(candidate, bin_path, bin_path_size);
}

static bool get_environment_value(const wchar_t *name, wchar_t *value, size_t value_size)
{
	DWORD length = GetEnvironmentVariableW(name, value, (DWORD)value_size);
	return length > 0 && length < value_size;
}

static bool get_registry_install_root(HKEY root, wchar_t *value, size_t value_size)
{
	DWORD value_bytes = (DWORD)(value_size * sizeof(wchar_t));
	LSTATUS status =
		RegGetValueW(root, L"SOFTWARE\\GStreamer1.0\\x86_64", L"InstallDir",
			     RRF_RT_REG_SZ | RRF_ZEROONFAILURE, NULL, value, &value_bytes);

	return status == ERROR_SUCCESS && value[0] != L'\0';
}

static bool find_gstreamer_bin(wchar_t *bin_path, size_t bin_path_size)
{
	wchar_t configured_path[PATH_BUFFER_SIZE];
	wchar_t standard_path[PATH_BUFFER_SIZE];
	wchar_t system_drive[16];

	if (get_environment_value(OBS_GSTREAMER_BIN_ENV, configured_path, PATH_BUFFER_SIZE) &&
	    normalize_runtime_bin(configured_path, bin_path, bin_path_size))
		return true;

	if (get_environment_value(GSTREAMER_ROOT_ENV, configured_path, PATH_BUFFER_SIZE) &&
	    try_runtime_root(configured_path, bin_path, bin_path_size))
		return true;

	if (get_registry_install_root(HKEY_CURRENT_USER, configured_path, PATH_BUFFER_SIZE) &&
	    try_runtime_root(configured_path, bin_path, bin_path_size))
		return true;

	if (get_registry_install_root(HKEY_LOCAL_MACHINE, configured_path, PATH_BUFFER_SIZE) &&
	    try_runtime_root(configured_path, bin_path, bin_path_size))
		return true;

	if (get_environment_value(L"SystemDrive", system_drive, sizeof(system_drive) / sizeof(system_drive[0])) &&
	    join_path(standard_path, PATH_BUFFER_SIZE, system_drive, L"gstreamer\\1.0\\mingw_x86_64\\bin") &&
	    normalize_runtime_bin(standard_path, bin_path, bin_path_size))
		return true;

	return normalize_runtime_bin(L"C:\\gstreamer\\1.0\\mingw_x86_64\\bin", bin_path, bin_path_size);
}

static bool get_core_path(wchar_t *core_path, size_t core_path_size)
{
	HMODULE bootstrap_module;
	wchar_t *last_backslash;
	wchar_t *last_slash;
	wchar_t *filename;
	DWORD length;

	if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				(LPCWSTR)(const void *)&core_module, &bootstrap_module))
		return false;

	length = GetModuleFileNameW(bootstrap_module, core_path, (DWORD)core_path_size);
	if (!length || length >= core_path_size)
		return false;

	last_backslash = wcsrchr(core_path, L'\\');
	last_slash = wcsrchr(core_path, L'/');
	filename = last_backslash;
	if (!filename || (last_slash && last_slash > filename))
		filename = last_slash;
	if (!filename)
		return false;

	filename++;
	if ((size_t)(filename - core_path) + wcslen(OBS_GSTREAMER_CORE_FILE) >= core_path_size)
		return false;

	memcpy(filename, OBS_GSTREAMER_CORE_FILE, (wcslen(OBS_GSTREAMER_CORE_FILE) + 1) * sizeof(wchar_t));
	return true;
}

static bool validate_loaded_modules(const wchar_t *gstreamer_bin)
{
	wchar_t expected_path[PATH_BUFFER_SIZE];
	wchar_t loaded_path[PATH_BUFFER_SIZE];

	for (size_t i = 0; i < sizeof(gstreamer_module_names) / sizeof(gstreamer_module_names[0]); i++) {
		HMODULE loaded_module = GetModuleHandleW(gstreamer_module_names[i]);
		if (!loaded_module)
			continue;

		if (!join_path(expected_path, PATH_BUFFER_SIZE, gstreamer_bin, gstreamer_module_names[i]))
			return false;

		DWORD length = GetModuleFileNameW(loaded_module, loaded_path, PATH_BUFFER_SIZE);
		if (!length || length >= PATH_BUFFER_SIZE || _wcsicmp(expected_path, loaded_path) != 0) {
			loader_blog(LOG_ERROR,
				    "[obs-gstreamer] %ls is already loaded from a different directory; refusing to mix "
				    "GStreamer runtimes",
				    gstreamer_module_names[i]);
			return false;
		}
	}

	return true;
}

static bool preload_gstreamer_modules(const wchar_t *gstreamer_bin)
{
	wchar_t module_path[PATH_BUFFER_SIZE];

	for (size_t i = 0; i < sizeof(gstreamer_module_names) / sizeof(gstreamer_module_names[0]); i++) {
		if (!join_path(module_path, PATH_BUFFER_SIZE, gstreamer_bin, gstreamer_module_names[i]))
			return false;

		gstreamer_modules[i] =
			LoadLibraryExW(module_path, NULL, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR |
								 LOAD_LIBRARY_SEARCH_USER_DIRS |
								 LOAD_LIBRARY_SEARCH_SYSTEM32);
		if (!gstreamer_modules[i]) {
			log_windows_error("preloading a GStreamer dependency", GetLastError());
			loader_blog(LOG_ERROR, "[obs-gstreamer] Failed dependency: %ls", gstreamer_module_names[i]);
			return false;
		}
	}

	return true;
}

static void unload_gstreamer_modules(void)
{
	for (size_t i = sizeof(gstreamer_modules) / sizeof(gstreamer_modules[0]); i > 0; i--) {
		if (gstreamer_modules[i - 1]) {
			FreeLibrary(gstreamer_modules[i - 1]);
			gstreamer_modules[i - 1] = NULL;
		}
	}
}

static void log_windows_error(const char *operation, DWORD error)
{
	char message[512] = {0};

	FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL, error,
		       MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_US), message, sizeof(message), NULL);
	loader_blog(LOG_ERROR, "[obs-gstreamer] %s failed: %s (%lu)", operation,
		    message[0] ? message : "unknown error", error);
}

bool obs_module_load(void)
{
	wchar_t gstreamer_bin[PATH_BUFFER_SIZE];
	wchar_t core_path[PATH_BUFFER_SIZE];
	core_set_pointer_t core_set_pointer;
	core_load_t core_load;
	core_ver_t core_ver;
	core_abi_t core_abi;

	if (core_module)
		return true;

	if (!find_gstreamer_bin(gstreamer_bin, PATH_BUFFER_SIZE)) {
		loader_blog(LOG_ERROR,
			    "[obs-gstreamer] GStreamer runtime not found. Install the 64-bit MinGW runtime or set "
			    "OBS_GSTREAMER_BIN to its bin directory.");
		return false;
	}

	if (!validate_loaded_modules(gstreamer_bin))
		return false;

	gstreamer_directory_cookie = AddDllDirectory(gstreamer_bin);
	if (!gstreamer_directory_cookie) {
		log_windows_error("AddDllDirectory", GetLastError());
		return false;
	}

	if (!preload_gstreamer_modules(gstreamer_bin))
		goto fail;

	if (!get_core_path(core_path, PATH_BUFFER_SIZE)) {
		loader_blog(LOG_ERROR, "[obs-gstreamer] Could not determine the path to " OBS_GSTREAMER_CORE_FILE_A);
		goto fail;
	}

	core_module = LoadLibraryExW(core_path, NULL, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR |
							     LOAD_LIBRARY_SEARCH_USER_DIRS |
							     LOAD_LIBRARY_SEARCH_SYSTEM32);
	if (!core_module) {
		log_windows_error("loading obs-gstreamer-core.bin", GetLastError());
		goto fail;
	}

	core_set_pointer = (core_set_pointer_t)(void *)GetProcAddress(core_module, "obs_module_set_pointer");
	core_load = (core_load_t)(void *)GetProcAddress(core_module, "obs_module_load");
	core_unload = (core_unload_t)(void *)GetProcAddress(core_module, "obs_module_unload");
	core_ver = (core_ver_t)(void *)GetProcAddress(core_module, "obs_module_ver");
	core_abi = (core_abi_t)(void *)GetProcAddress(core_module, "obs_gstreamer_core_abi");

	if (!core_set_pointer || !core_load || !core_ver || !core_abi) {
		loader_blog(LOG_ERROR, "[obs-gstreamer] obs-gstreamer-core.bin is missing required module exports");
		goto fail;
	}

	if (core_abi() != OBS_GSTREAMER_CORE_ABI) {
		loader_blog(LOG_ERROR,
			    "[obs-gstreamer] obs-gstreamer.dll and obs-gstreamer-core.bin are from incompatible "
			    "packages");
		goto fail;
	}

	uint32_t core_api_version = core_ver() & 0xFFFF0000;
	if (core_api_version > LIBOBS_API_VER) {
		loader_blog(LOG_ERROR,
			    "[obs-gstreamer] obs-gstreamer-core.bin was compiled for newer libobs %u.%u",
			    (core_api_version >> 24) & 0xFF, (core_api_version >> 16) & 0xFF);
		goto fail;
	}

	core_set_pointer(obs_current_module());
	if (!core_load()) {
		loader_blog(LOG_ERROR, "[obs-gstreamer] obs-gstreamer-core.bin failed to initialize");
		goto fail;
	}

	loader_blog(LOG_INFO, "[obs-gstreamer] using explicitly registered GStreamer runtime: %ls", gstreamer_bin);
	return true;

fail:
	if (core_module) {
		FreeLibrary(core_module);
		core_module = NULL;
		core_unload = NULL;
	}
	unload_gstreamer_modules();
	if (gstreamer_directory_cookie) {
		RemoveDllDirectory(gstreamer_directory_cookie);
		gstreamer_directory_cookie = NULL;
	}
	return false;
}

void obs_module_unload(void)
{
	if (core_unload)
		core_unload();

	/*
	 * Match libobs' module lifetime policy: initialized plugin libraries stay
	 * mapped until process exit. GStreamer may retain callbacks, worker
	 * threads, and its own dynamically loaded modules after core_unload().
	 */
	core_unload = NULL;
}
