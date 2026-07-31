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

#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0602
#endif
#include <windows.h>
#include <objbase.h>
#include <shobjidl.h>
#include <sys/stat.h>
#include <winreg.h>

#include <obs/obs-module.h>
#include <obs/util/config-file.h>
#include <obs/util/platform.h>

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
#define RUNTIME_CONFIG_FILE "runtime.ini"
#define RUNTIME_CONFIG_SECTION "Runtime"
#define RUNTIME_CONFIG_PATH "Path"
#define RUNTIME_CONFIG_RELATIVE "RelativeToOBSRoot"
#define PATH_BUFFER_SIZE 1024

typedef void (*core_set_pointer_t)(obs_module_t *module);
typedef bool (*core_load_t)(void);
typedef void (*core_unload_t)(void);
typedef uint32_t (*core_ver_t)(void);
typedef uint32_t (*core_abi_t)(void);
typedef void (*blogva_t)(int log_level, const char *format, va_list args);
typedef void (*obs_frontend_cb_t)(void *private_data);
typedef void (*obs_frontend_add_tools_menu_item_t)(const char *name, obs_frontend_cb_t callback,
						    void *private_data);
typedef void *(*obs_frontend_get_main_window_handle_t)(void);

static HMODULE core_module;
static core_unload_t core_unload;
static DLL_DIRECTORY_COOKIE gstreamer_directory_cookie;
static HMODULE gstreamer_modules[7];
static obs_frontend_get_main_window_handle_t get_main_window_handle;
static wchar_t active_runtime_root[PATH_BUFFER_SIZE];
static bool core_ready;
static bool tools_menu_registered;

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

static bool is_absolute_path(const wchar_t *path)
{
	size_t length;

	if (!path || !*path)
		return false;
	length = wcslen(path);

	return ((length >= 3 &&
		 ((path[0] >= L'A' && path[0] <= L'Z') || (path[0] >= L'a' && path[0] <= L'z')) &&
		 path[1] == L':' && (path[2] == L'\\' || path[2] == L'/')) ||
		(length >= 2 && path[0] == L'\\' && path[1] == L'\\'));
}

static void trim_trailing_separators(wchar_t *path)
{
	size_t length = wcslen(path);

	while (length > 3 && (path[length - 1] == L'\\' || path[length - 1] == L'/'))
		path[--length] = L'\0';
}

static bool canonicalize_absolute_path(const wchar_t *candidate, wchar_t *full_path, size_t full_path_size)
{
	DWORD length;

	if (!is_absolute_path(candidate))
		return false;

	length = GetFullPathNameW(candidate, (DWORD)full_path_size, full_path, NULL);
	if (!length || length >= full_path_size)
		return false;

	trim_trailing_separators(full_path);
	return true;
}

static bool remove_last_path_component(wchar_t *path)
{
	wchar_t *last_backslash;
	wchar_t *last_slash;
	wchar_t *separator;

	trim_trailing_separators(path);
	last_backslash = wcsrchr(path, L'\\');
	last_slash = wcsrchr(path, L'/');
	separator = last_backslash;
	if (!separator || (last_slash && last_slash > separator))
		separator = last_slash;
	if (!separator)
		return false;

	if (separator == path + 2 && path[1] == L':')
		separator[1] = L'\0';
	else
		*separator = L'\0';

	return true;
}

static bool get_obs_root(wchar_t *obs_root, size_t obs_root_size)
{
	DWORD length = GetModuleFileNameW(NULL, obs_root, (DWORD)obs_root_size);

	if (!length || length >= obs_root_size)
		return false;

	/* ...\\bin\\64bit\\obs64.exe -> the portable/install root. */
	return remove_last_path_component(obs_root) && remove_last_path_component(obs_root) &&
	       remove_last_path_component(obs_root);
}

static bool path_is_within(const wchar_t *parent, const wchar_t *path)
{
	size_t parent_length = wcslen(parent);

	if (_wcsnicmp(parent, path, parent_length) != 0)
		return false;

	return path[parent_length] == L'\0' || path[parent_length] == L'\\' || path[parent_length] == L'/';
}

static bool path_is_directory(const wchar_t *path)
{
	DWORD attributes = GetFileAttributesW(path);
	return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

static bool path_is_file(const wchar_t *path)
{
	DWORD attributes = GetFileAttributesW(path);
	return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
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

	if (!candidate || !*candidate)
		return false;

	if (!canonicalize_absolute_path(candidate, full_path, PATH_BUFFER_SIZE) || !runtime_exists(full_path))
		return false;

	return copy_path(bin_path, bin_path_size, full_path);
}

static bool try_runtime_root_direct(const wchar_t *candidate_path, wchar_t *root_path, size_t root_path_size,
				    wchar_t *bin_path, size_t bin_path_size)
{
	wchar_t full_path[PATH_BUFFER_SIZE];
	wchar_t candidate[PATH_BUFFER_SIZE];
	const wchar_t *leaf;
	wchar_t *last_backslash;
	wchar_t *last_slash;

	if (!canonicalize_absolute_path(candidate_path, full_path, PATH_BUFFER_SIZE))
		return false;

	if (normalize_runtime_bin(full_path, bin_path, bin_path_size)) {
		if (!copy_path(root_path, root_path_size, full_path))
			return false;

		last_backslash = wcsrchr(root_path, L'\\');
		last_slash = wcsrchr(root_path, L'/');
		leaf = last_backslash;
		if (!leaf || (last_slash && last_slash > leaf))
			leaf = last_slash;
		leaf = leaf ? leaf + 1 : root_path;
		if (_wcsicmp(leaf, L"bin") == 0 && !remove_last_path_component(root_path))
			return false;
		return true;
	}

	if (!join_path(candidate, PATH_BUFFER_SIZE, full_path, L"bin") ||
	    !normalize_runtime_bin(candidate, bin_path, bin_path_size))
		return false;

	return copy_path(root_path, root_path_size, full_path);
}

static bool try_runtime_root(const wchar_t *candidate_path, wchar_t *root_path, size_t root_path_size,
			     wchar_t *bin_path, size_t bin_path_size)
{
	wchar_t installer_layout[PATH_BUFFER_SIZE];

	if (try_runtime_root_direct(candidate_path, root_path, root_path_size, bin_path, bin_path_size))
		return true;

	/* The official installer places its relocatable tree below this suffix. */
	if (!join_path(installer_layout, PATH_BUFFER_SIZE, candidate_path, L"1.0\\mingw_x86_64"))
		return false;

	return try_runtime_root_direct(installer_layout, root_path, root_path_size, bin_path, bin_path_size);
}

enum runtime_validation_result {
	RUNTIME_VALID,
	RUNTIME_FILE_MISSING,
	RUNTIME_WRONG_ARCHITECTURE,
};

static enum runtime_validation_result validate_runtime_tree(const wchar_t *root_path, const wchar_t *bin_path,
						     wchar_t *problem_path, size_t problem_path_size)
{
	wchar_t candidate[PATH_BUFFER_SIZE] = {0};
	DWORD binary_type;

	for (size_t i = 0; i < sizeof(gstreamer_module_names) / sizeof(gstreamer_module_names[0]); i++) {
		if (!join_path(candidate, PATH_BUFFER_SIZE, bin_path, gstreamer_module_names[i])) {
			copy_path(problem_path, problem_path_size, L"(path is too long)");
			return RUNTIME_FILE_MISSING;
		}
		if (!path_is_file(candidate)) {
			copy_path(problem_path, problem_path_size, candidate);
			return RUNTIME_FILE_MISSING;
		}
	}

	if (!join_path(candidate, PATH_BUFFER_SIZE, root_path, L"lib\\gstreamer-1.0")) {
		copy_path(problem_path, problem_path_size, L"(path is too long)");
		return RUNTIME_FILE_MISSING;
	}
	if (!path_is_directory(candidate)) {
		copy_path(problem_path, problem_path_size, candidate);
		return RUNTIME_FILE_MISSING;
	}

	if (!join_path(candidate, PATH_BUFFER_SIZE, root_path,
		       L"libexec\\gstreamer-1.0\\gst-plugin-scanner.exe")) {
		copy_path(problem_path, problem_path_size, L"(path is too long)");
		return RUNTIME_FILE_MISSING;
	}
	if (!path_is_file(candidate)) {
		copy_path(problem_path, problem_path_size, candidate);
		return RUNTIME_FILE_MISSING;
	}

	if (!GetBinaryTypeW(candidate, &binary_type) || binary_type != SCS_64BIT_BINARY) {
		copy_path(problem_path, problem_path_size, candidate);
		return RUNTIME_WRONG_ARCHITECTURE;
	}

	if (problem_path_size)
		problem_path[0] = L'\0';
	return RUNTIME_VALID;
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

static bool read_saved_runtime(wchar_t *candidate_path, size_t candidate_path_size, bool *has_saved_runtime)
{
	config_t *config = NULL;
	char *config_path = obs_module_config_path(RUNTIME_CONFIG_FILE);
	const char *stored_path;
	wchar_t *stored_path_wide = NULL;
	wchar_t obs_root[PATH_BUFFER_SIZE];
	wchar_t combined_path[PATH_BUFFER_SIZE];
	bool relative;
	bool result = false;

	*has_saved_runtime = false;
	if (!config_path)
		return false;

	if (config_open(&config, config_path, CONFIG_OPEN_EXISTING) != CONFIG_SUCCESS)
		goto cleanup;

	if (!config_has_user_value(config, RUNTIME_CONFIG_SECTION, RUNTIME_CONFIG_PATH))
		goto cleanup;

	*has_saved_runtime = true;
	stored_path = config_get_string(config, RUNTIME_CONFIG_SECTION, RUNTIME_CONFIG_PATH);
	if (!stored_path || !*stored_path || !os_utf8_to_wcs_ptr(stored_path, 0, &stored_path_wide))
		goto cleanup;

	relative = config_get_bool(config, RUNTIME_CONFIG_SECTION, RUNTIME_CONFIG_RELATIVE);
	if (!relative) {
		result = canonicalize_absolute_path(stored_path_wide, candidate_path, candidate_path_size);
		goto cleanup;
	}

	if (is_absolute_path(stored_path_wide) || !get_obs_root(obs_root, PATH_BUFFER_SIZE) ||
	    !join_path(combined_path, PATH_BUFFER_SIZE, obs_root, stored_path_wide) ||
	    !canonicalize_absolute_path(combined_path, candidate_path, candidate_path_size) ||
	    !path_is_within(obs_root, candidate_path))
		goto cleanup;

	result = true;

cleanup:
	if (stored_path_wide)
		bfree(stored_path_wide);
	if (config)
		config_close(config);
	bfree(config_path);
	return result;
}

static bool save_runtime(const wchar_t *root_path, bool *saved_relative)
{
	config_t *config = NULL;
	char *config_directory = NULL;
	char *config_path = NULL;
	char *stored_path_utf8 = NULL;
	wchar_t obs_root[PATH_BUFFER_SIZE];
	const wchar_t *stored_path = root_path;
	bool relative = false;
	bool result = false;

	if (get_obs_root(obs_root, PATH_BUFFER_SIZE) && path_is_within(obs_root, root_path)) {
		relative = true;
		stored_path = root_path + wcslen(obs_root);
		while (*stored_path == L'\\' || *stored_path == L'/')
			stored_path++;
		if (!*stored_path)
			stored_path = L".";
	}

	if (!os_wcs_to_utf8_ptr(stored_path, 0, &stored_path_utf8))
		goto cleanup;

	config_directory = obs_module_config_path(NULL);
	if (!config_directory)
		goto cleanup;
	os_mkdirs(config_directory);

	config_path = obs_module_config_path(RUNTIME_CONFIG_FILE);
	if (!config_path || config_open(&config, config_path, CONFIG_OPEN_ALWAYS) != CONFIG_SUCCESS)
		goto cleanup;

	config_set_string(config, RUNTIME_CONFIG_SECTION, RUNTIME_CONFIG_PATH, stored_path_utf8);
	config_set_bool(config, RUNTIME_CONFIG_SECTION, RUNTIME_CONFIG_RELATIVE, relative);
	result = config_save_safe(config, "tmp", NULL) == CONFIG_SUCCESS;

cleanup:
	if (config)
		config_close(config);
	if (stored_path_utf8)
		bfree(stored_path_utf8);
	if (config_path)
		bfree(config_path);
	if (config_directory)
		bfree(config_directory);
	if (saved_relative)
		*saved_relative = result && relative;
	return result;
}

static bool accept_runtime_candidate(const wchar_t *candidate_path, wchar_t *root_path, size_t root_path_size,
				     wchar_t *bin_path, size_t bin_path_size, wchar_t *missing_path,
				     size_t missing_path_size)
{
	if (!try_runtime_root(candidate_path, root_path, root_path_size, bin_path, bin_path_size))
		return false;

	return validate_runtime_tree(root_path, bin_path, missing_path, missing_path_size) == RUNTIME_VALID;
}

static bool find_gstreamer_runtime(wchar_t *root_path, size_t root_path_size, wchar_t *bin_path,
				   size_t bin_path_size)
{
	wchar_t configured_path[PATH_BUFFER_SIZE];
	wchar_t missing_path[PATH_BUFFER_SIZE] = {0};
	wchar_t obs_root[PATH_BUFFER_SIZE];
	wchar_t portable_path[PATH_BUFFER_SIZE];
	wchar_t standard_path[PATH_BUFFER_SIZE];
	wchar_t system_drive[16];
	bool has_saved_runtime;

	if (get_environment_value(OBS_GSTREAMER_BIN_ENV, configured_path, PATH_BUFFER_SIZE) &&
	    accept_runtime_candidate(configured_path, root_path, root_path_size, bin_path, bin_path_size,
				     missing_path, PATH_BUFFER_SIZE))
		return true;

	if (read_saved_runtime(configured_path, PATH_BUFFER_SIZE, &has_saved_runtime)) {
		if (accept_runtime_candidate(configured_path, root_path, root_path_size, bin_path, bin_path_size,
					     missing_path, PATH_BUFFER_SIZE))
			return true;

		loader_blog(LOG_ERROR,
			    "[obs-gstreamer] The saved GStreamer runtime is incomplete or unavailable: %ls",
			    missing_path[0] ? missing_path : configured_path);
		return false;
	}

	if (has_saved_runtime) {
		loader_blog(LOG_ERROR,
			    "[obs-gstreamer] The saved GStreamer runtime path is invalid. Use Tools > GStreamer "
			    "Runtime Settings to select it again.");
		return false;
	}

	if (get_obs_root(obs_root, PATH_BUFFER_SIZE) &&
	    join_path(portable_path, PATH_BUFFER_SIZE, obs_root, L"gstreamer") &&
	    accept_runtime_candidate(portable_path, root_path, root_path_size, bin_path, bin_path_size,
				     missing_path, PATH_BUFFER_SIZE))
		return true;

	if (get_environment_value(GSTREAMER_ROOT_ENV, configured_path, PATH_BUFFER_SIZE) &&
	    accept_runtime_candidate(configured_path, root_path, root_path_size, bin_path, bin_path_size,
				     missing_path, PATH_BUFFER_SIZE))
		return true;

	if (get_registry_install_root(HKEY_CURRENT_USER, configured_path, PATH_BUFFER_SIZE) &&
	    accept_runtime_candidate(configured_path, root_path, root_path_size, bin_path, bin_path_size,
				     missing_path, PATH_BUFFER_SIZE))
		return true;

	if (get_registry_install_root(HKEY_LOCAL_MACHINE, configured_path, PATH_BUFFER_SIZE) &&
	    accept_runtime_candidate(configured_path, root_path, root_path_size, bin_path, bin_path_size,
				     missing_path, PATH_BUFFER_SIZE))
		return true;

	if (get_environment_value(L"SystemDrive", system_drive, sizeof(system_drive) / sizeof(system_drive[0])) &&
	    join_path(standard_path, PATH_BUFFER_SIZE, system_drive, L"gstreamer") &&
	    accept_runtime_candidate(standard_path, root_path, root_path_size, bin_path, bin_path_size,
				     missing_path, PATH_BUFFER_SIZE))
		return true;

	return accept_runtime_candidate(L"C:\\gstreamer", root_path, root_path_size, bin_path, bin_path_size,
					missing_path, PATH_BUFFER_SIZE);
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

enum folder_pick_result {
	FOLDER_PICK_CANCELLED,
	FOLDER_PICK_SELECTED,
	FOLDER_PICK_ERROR,
};

static HWND get_obs_window(void)
{
	return get_main_window_handle ? (HWND)get_main_window_handle() : NULL;
}

static enum folder_pick_result pick_runtime_folder(HWND owner, const wchar_t *initial_path, wchar_t *selected_path,
						    size_t selected_path_size)
{
	IFileOpenDialog *dialog = NULL;
	IShellItem *selected_item = NULL;
	IShellItem *initial_item = NULL;
	PWSTR selected_value = NULL;
	FILEOPENDIALOGOPTIONS options;
	HRESULT initialize_result;
	HRESULT result;
	bool uninitialize_com = false;
	enum folder_pick_result pick_result = FOLDER_PICK_ERROR;

	initialize_result = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
	if (SUCCEEDED(initialize_result))
		uninitialize_com = true;
	else if (initialize_result != RPC_E_CHANGED_MODE)
		goto cleanup;

	result = CoCreateInstance(&CLSID_FileOpenDialog, NULL, CLSCTX_INPROC_SERVER, &IID_IFileOpenDialog,
				  (void **)&dialog);
	if (FAILED(result))
		goto cleanup;

	result = IFileOpenDialog_GetOptions(dialog, &options);
	if (FAILED(result))
		goto cleanup;

	result = IFileOpenDialog_SetOptions(dialog, options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM |
						       FOS_PATHMUSTEXIST | FOS_NOCHANGEDIR |
						       FOS_DONTADDTORECENT);
	if (FAILED(result))
		goto cleanup;

	IFileOpenDialog_SetTitle(dialog, L"Select the GStreamer installation folder");
	IFileOpenDialog_SetOkButtonLabel(dialog, L"Use this folder");

	if (initial_path && path_is_directory(initial_path) &&
	    SUCCEEDED(SHCreateItemFromParsingName(initial_path, NULL, &IID_IShellItem, (void **)&initial_item)))
		IFileOpenDialog_SetFolder(dialog, initial_item);

	result = IFileOpenDialog_Show(dialog, owner);
	if (result == HRESULT_FROM_WIN32(ERROR_CANCELLED)) {
		pick_result = FOLDER_PICK_CANCELLED;
		goto cleanup;
	}
	if (FAILED(result))
		goto cleanup;

	result = IFileOpenDialog_GetResult(dialog, &selected_item);
	if (FAILED(result))
		goto cleanup;

	result = IShellItem_GetDisplayName(selected_item, SIGDN_FILESYSPATH, &selected_value);
	if (FAILED(result) || !selected_value || !copy_path(selected_path, selected_path_size, selected_value))
		goto cleanup;

	pick_result = FOLDER_PICK_SELECTED;

cleanup:
	if (selected_value)
		CoTaskMemFree(selected_value);
	if (initial_item)
		IShellItem_Release(initial_item);
	if (selected_item)
		IShellItem_Release(selected_item);
	if (dialog)
		IFileOpenDialog_Release(dialog);
	if (uninitialize_com)
		CoUninitialize();
	return pick_result;
}

static void get_picker_initial_path(wchar_t *initial_path, size_t initial_path_size)
{
	wchar_t obs_root[PATH_BUFFER_SIZE];
	wchar_t saved_path[PATH_BUFFER_SIZE];
	bool has_saved_runtime;

	if (active_runtime_root[0] && copy_path(initial_path, initial_path_size, active_runtime_root))
		return;

	if (read_saved_runtime(saved_path, PATH_BUFFER_SIZE, &has_saved_runtime) && path_is_directory(saved_path) &&
	    copy_path(initial_path, initial_path_size, saved_path))
		return;

	if (!get_obs_root(obs_root, PATH_BUFFER_SIZE)) {
		initial_path[0] = L'\0';
		return;
	}

	if (join_path(saved_path, PATH_BUFFER_SIZE, obs_root, L"gstreamer") && path_is_directory(saved_path) &&
	    copy_path(initial_path, initial_path_size, saved_path))
		return;

	copy_path(initial_path, initial_path_size, obs_root);
}

static void runtime_settings_callback(void *private_data)
{
	wchar_t initial_path[PATH_BUFFER_SIZE];
	wchar_t selected_path[PATH_BUFFER_SIZE];
	wchar_t root_path[PATH_BUFFER_SIZE];
	wchar_t bin_path[PATH_BUFFER_SIZE];
	wchar_t missing_path[PATH_BUFFER_SIZE] = {0};
	wchar_t message[PATH_BUFFER_SIZE];
	HWND owner = get_obs_window();
	bool saved_relative;
	bool already_active;
	enum runtime_validation_result validation_result;
	int length;

	UNUSED_PARAMETER(private_data);
	get_picker_initial_path(initial_path, PATH_BUFFER_SIZE);

	enum folder_pick_result pick_result =
		pick_runtime_folder(owner, initial_path, selected_path, PATH_BUFFER_SIZE);
	if (pick_result == FOLDER_PICK_CANCELLED)
		return;
	if (pick_result == FOLDER_PICK_ERROR) {
		MessageBoxW(owner, L"Windows could not open the folder selector. No setting was changed.",
			    L"GStreamer Runtime", MB_OK | MB_ICONERROR);
		return;
	}

	if (!try_runtime_root(selected_path, root_path, PATH_BUFFER_SIZE, bin_path, PATH_BUFFER_SIZE)) {
		MessageBoxW(owner,
			    L"That folder does not contain a 64-bit MinGW GStreamer runtime.\n\n"
			    L"Select the GStreamer folder, its 1.0\\mingw_x86_64 folder, or its bin folder.",
			    L"GStreamer Runtime Not Found", MB_OK | MB_ICONWARNING);
		return;
	}

	validation_result = validate_runtime_tree(root_path, bin_path, missing_path, PATH_BUFFER_SIZE);
	if (validation_result != RUNTIME_VALID) {
		if (validation_result == RUNTIME_WRONG_ARCHITECTURE) {
			length = swprintf(message, PATH_BUFFER_SIZE,
					  L"The selected folder is not a 64-bit GStreamer runtime.\n\nFile:\n%ls\n\n"
					  L"Install the MinGW 64-bit runtime, then select it again.",
					  missing_path);
			MessageBoxW(owner, length >= 0 ? message : L"The selected runtime is not 64-bit.",
				    L"Wrong GStreamer Architecture", MB_OK | MB_ICONWARNING);
			return;
		}

		length = swprintf(message, PATH_BUFFER_SIZE,
				  L"The selected GStreamer installation is incomplete.\n\nMissing:\n%ls\n\n"
				  L"Install or copy the complete MinGW 64-bit runtime, then select it again.",
				  missing_path);
		MessageBoxW(owner, length >= 0 ? message : L"The selected GStreamer installation is incomplete.",
			    L"Incomplete GStreamer Runtime", MB_OK | MB_ICONWARNING);
		return;
	}

	if (!save_runtime(root_path, &saved_relative)) {
		MessageBoxW(owner, L"OBS could not save the GStreamer runtime setting. No setting was changed.",
			    L"GStreamer Runtime", MB_OK | MB_ICONERROR);
		return;
	}

	already_active = core_ready && _wcsicmp(active_runtime_root, root_path) == 0;
	length = swprintf(message, PATH_BUFFER_SIZE,
			  already_active
				  ? L"This GStreamer runtime is already active.\n\n%ls\n\n"
				    L"The setting was saved %ls."
				  : L"GStreamer runtime saved.\n\n%ls\n\n"
				    L"Restart OBS to activate it. The setting was saved %ls.",
			  root_path, saved_relative ? L"relative to the OBS folder for portable use" : L"as an absolute path");
	MessageBoxW(owner, length >= 0 ? message : L"The GStreamer runtime setting was saved.",
		    L"GStreamer Runtime", MB_OK | MB_ICONINFORMATION);

	loader_blog(LOG_INFO, "[obs-gstreamer] saved GStreamer runtime: %ls (%s)", root_path,
		    saved_relative ? "portable-relative" : "absolute");
}

static bool register_runtime_tools_menu(void)
{
	HMODULE frontend_module;
	obs_frontend_add_tools_menu_item_t add_tools_menu_item;

	if (tools_menu_registered)
		return true;

	frontend_module = GetModuleHandleW(L"obs-frontend-api.dll");
	if (!frontend_module) {
		loader_blog(LOG_ERROR, "[obs-gstreamer] obs-frontend-api.dll is not loaded; settings menu unavailable");
		return false;
	}

	add_tools_menu_item = (obs_frontend_add_tools_menu_item_t)(void *)
		GetProcAddress(frontend_module, "obs_frontend_add_tools_menu_item");
	get_main_window_handle = (obs_frontend_get_main_window_handle_t)(void *)
		GetProcAddress(frontend_module, "obs_frontend_get_main_window_handle");
	if (!add_tools_menu_item || !get_main_window_handle) {
		loader_blog(LOG_ERROR, "[obs-gstreamer] required OBS frontend settings APIs are unavailable");
		get_main_window_handle = NULL;
		return false;
	}

	add_tools_menu_item("GStreamer Runtime Settings...", runtime_settings_callback, NULL);
	tools_menu_registered = true;
	return true;
}

bool obs_module_load(void)
{
	wchar_t gstreamer_root[PATH_BUFFER_SIZE];
	wchar_t gstreamer_bin[PATH_BUFFER_SIZE];
	wchar_t core_path[PATH_BUFFER_SIZE];
	core_set_pointer_t core_set_pointer;
	core_load_t core_load;
	core_ver_t core_ver;
	core_abi_t core_abi;

	register_runtime_tools_menu();

	if (core_ready)
		return true;

	if (!find_gstreamer_runtime(gstreamer_root, PATH_BUFFER_SIZE, gstreamer_bin, PATH_BUFFER_SIZE)) {
		loader_blog(LOG_WARNING,
			    "[obs-gstreamer] GStreamer features are inactive. Use Tools > GStreamer Runtime "
			    "Settings, then restart OBS.");
		return true;
	}

	if (!validate_loaded_modules(gstreamer_bin))
		goto unavailable;

	gstreamer_directory_cookie = AddDllDirectory(gstreamer_bin);
	if (!gstreamer_directory_cookie) {
		log_windows_error("AddDllDirectory", GetLastError());
		goto unavailable;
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

	copy_path(active_runtime_root, PATH_BUFFER_SIZE, gstreamer_root);
	core_ready = true;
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

unavailable:
	loader_blog(LOG_WARNING,
		    "[obs-gstreamer] Bootstrap loaded in configuration-only mode. Use Tools > GStreamer Runtime "
		    "Settings, then restart OBS.");
	return true;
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
	core_ready = false;
}
