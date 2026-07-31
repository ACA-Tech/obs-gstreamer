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
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0602
#endif
#include <windows.h>
#include <commctrl.h>
#include <objbase.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <sys/stat.h>
#include <winver.h>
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
#define SETTINGS_LABEL_BUFFER_SIZE (PATH_BUFFER_SIZE + 256)
#define VERSION_BUFFER_SIZE 96
#define RUNTIME_INVENTORY_COUNT 9
#define GSTREAMER_DOWNLOAD_URL L"https://gstreamer.freedesktop.org/download/#windows"

#define IDC_RUNTIME_BROWSE 2001
#define IDC_RUNTIME_PATH 2002
#define IDC_RUNTIME_VERSION 2003
#define IDC_RUNTIME_ACTIVE 2004
#define IDC_RUNTIME_SUMMARY 2005
#define IDC_RUNTIME_INVENTORY 2006
#define IDC_RUNTIME_DOWNLOAD 2007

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

struct runtime_inventory_descriptor {
	const wchar_t *relative_path;
	bool directory;
	bool package_version_fallback;
	bool scanner;
};

static const struct runtime_inventory_descriptor runtime_inventory[] = {
	{L"bin\\libgstreamer-1.0-0.dll", false, true, false},
	{L"bin\\libglib-2.0-0.dll", false, false, false},
	{L"bin\\libgobject-2.0-0.dll", false, false, false},
	{L"bin\\libgstapp-1.0-0.dll", false, true, false},
	{L"bin\\libgstaudio-1.0-0.dll", false, true, false},
	{L"bin\\libgstnet-1.0-0.dll", false, true, false},
	{L"bin\\libgstvideo-1.0-0.dll", false, true, false},
	{L"lib\\gstreamer-1.0", true, false, false},
	{L"libexec\\gstreamer-1.0\\gst-plugin-scanner.exe", false, true, true},
};

_Static_assert(sizeof(runtime_inventory) / sizeof(runtime_inventory[0]) == RUNTIME_INVENTORY_COUNT,
	       "runtime inventory count must match the descriptor table");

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
			    "[obs-gstreamer] The saved GStreamer runtime path is invalid. Use Tools > OBS-gstreamer "
			    "settings to select it again.");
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

struct runtime_settings_state {
	HWND dialog;
	HWND path_edit;
	HWND version_label;
	HWND active_label;
	HWND summary_label;
	HWND inventory_list;
	HWND save_button;
	HFONT body_font;
	HFONT heading_font;
	UINT dpi;
	int layout_width;
	int layout_height;
	bool horizontal_scroll;
	bool vertical_scroll;
	wchar_t original_root[PATH_BUFFER_SIZE];
	wchar_t draft_root[PATH_BUFFER_SIZE];
	wchar_t draft_bin[PATH_BUFFER_SIZE];
	wchar_t active_root[PATH_BUFFER_SIZE];
	wchar_t override_root[PATH_BUFFER_SIZE];
	bool draft_valid;
	bool dirty;
	bool core_was_ready;
	bool saved_baseline_valid;
	bool override_active;
	bool override_blocks_selected;
	bool accepted;
	bool controls_created;
	bool download_is_button;
	bool initial_dpi_changed;
	bool saved;
	bool saved_relative;
	bool restart_required;
};

union runtime_dialog_template_buffer {
	DLGTEMPLATE alignment;
	BYTE data[512];
};

static bool paths_equal(const wchar_t *first, const wchar_t *second)
{
	return _wcsicmp(first, second) == 0;
}

static const wchar_t *path_leaf(const wchar_t *path)
{
	const wchar_t *last_backslash = wcsrchr(path, L'\\');
	const wchar_t *last_slash = wcsrchr(path, L'/');
	const wchar_t *separator = last_backslash;

	if (!separator || (last_slash && last_slash > separator))
		separator = last_slash;
	return separator ? separator + 1 : path;
}

/*
 * Unlike the startup resolver, this deliberately does not require files to be
 * present. The settings inventory must be able to show a partially installed
 * runtime and identify each missing item independently.
 */
static bool resolve_runtime_root_for_display(const wchar_t *selected_path, wchar_t *root_path,
					     size_t root_path_size, wchar_t *bin_path, size_t bin_path_size)
{
	wchar_t full_path[PATH_BUFFER_SIZE];
	wchar_t nested_root[PATH_BUFFER_SIZE];

	if (!canonicalize_absolute_path(selected_path, full_path, PATH_BUFFER_SIZE))
		return false;

	if (_wcsicmp(path_leaf(full_path), L"bin") == 0) {
		if (!copy_path(root_path, root_path_size, full_path) || !remove_last_path_component(root_path))
			return false;
	} else if (join_path(nested_root, PATH_BUFFER_SIZE, full_path, L"1.0\\mingw_x86_64") &&
		   path_is_directory(nested_root)) {
		if (!copy_path(root_path, root_path_size, nested_root))
			return false;
	} else if (!copy_path(root_path, root_path_size, full_path)) {
		return false;
	}

	return join_path(bin_path, bin_path_size, root_path, L"bin");
}

static void format_version_parts(DWORD version_ms, DWORD version_ls, wchar_t *version, size_t version_size)
{
	unsigned int parts[] = {HIWORD(version_ms), LOWORD(version_ms), HIWORD(version_ls), LOWORD(version_ls)};
	size_t count = 4;

	while (count > 3 && parts[count - 1] == 0)
		count--;

	if (count == 3)
		swprintf(version, version_size, L"%u.%u.%u", parts[0], parts[1], parts[2]);
	else
		swprintf(version, version_size, L"%u.%u.%u.%u", parts[0], parts[1], parts[2], parts[3]);
}

static bool get_file_version(const wchar_t *file_path, wchar_t *version, size_t version_size)
{
	VS_FIXEDFILEINFO *fixed_info = NULL;
	DWORD ignored_handle;
	DWORD data_size = GetFileVersionInfoSizeW(file_path, &ignored_handle);
	UINT fixed_info_size = 0;
	void *version_data;
	DWORD version_ms;
	DWORD version_ls;
	bool result = false;

	if (!data_size)
		return false;

	version_data = HeapAlloc(GetProcessHeap(), 0, data_size);
	if (!version_data)
		return false;

	if (!GetFileVersionInfoW(file_path, 0, data_size, version_data) ||
	    !VerQueryValueW(version_data, L"\\", (void **)&fixed_info, &fixed_info_size) ||
	    fixed_info_size < sizeof(*fixed_info) || fixed_info->dwSignature != VS_FFI_SIGNATURE)
		goto cleanup;

	version_ms = fixed_info->dwProductVersionMS;
	version_ls = fixed_info->dwProductVersionLS;
	if (!version_ms && !version_ls) {
		version_ms = fixed_info->dwFileVersionMS;
		version_ls = fixed_info->dwFileVersionLS;
	}
	if (!version_ms && !version_ls)
		goto cleanup;

	format_version_parts(version_ms, version_ls, version, version_size);
	result = true;

cleanup:
	HeapFree(GetProcessHeap(), 0, version_data);
	return result;
}

static bool get_runtime_package_version(const wchar_t *root_path, wchar_t *version, size_t version_size)
{
	wchar_t uninstaller_path[PATH_BUFFER_SIZE];
	wchar_t uninstaller_name[32];

	/* Inno Setup may increment this suffix if another uninstaller already exists. */
	for (unsigned int index = 0; index < 10; index++) {
		swprintf(uninstaller_name, sizeof(uninstaller_name) / sizeof(uninstaller_name[0]), L"unins%03u.exe",
			 index);
		if (join_path(uninstaller_path, PATH_BUFFER_SIZE, root_path, uninstaller_name) &&
		    get_file_version(uninstaller_path, version, version_size))
			return true;
	}

	return false;
}

static void set_control_font(HWND control, HFONT font)
{
	if (control && font)
		SendMessageW(control, WM_SETFONT, (WPARAM)font, TRUE);
}

static HWND create_settings_control(HWND parent, DWORD extended_style, const wchar_t *class_name,
				    const wchar_t *text, DWORD style, int x, int y, int width, int height,
				    int control_id, HFONT font)
{
	HWND control = CreateWindowExW(extended_style, class_name, text, WS_CHILD | WS_VISIBLE | style, x, y, width,
				       height, parent, (HMENU)(INT_PTR)control_id, NULL, NULL);
	set_control_font(control, font);
	return control;
}

static void insert_inventory_column(HWND list, int column, const wchar_t *text, int width)
{
	LVCOLUMNW list_column = {0};

	list_column.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_SUBITEM;
	list_column.pszText = (wchar_t *)text;
	list_column.cx = width;
	list_column.iSubItem = column;
	ListView_InsertColumn(list, column, &list_column);
}

static void insert_inventory_row(HWND list, int row, const wchar_t *status, const wchar_t *item,
				 const wchar_t *version, bool usable)
{
	LVITEMW list_item = {0};

	list_item.mask = LVIF_TEXT | LVIF_PARAM;
	list_item.iItem = row;
	list_item.iSubItem = 0;
	list_item.pszText = (wchar_t *)status;
	list_item.lParam = usable ? 1 : 0;
	ListView_InsertItem(list, &list_item);
	ListView_SetItemText(list, row, 1, (wchar_t *)item);
	ListView_SetItemText(list, row, 2, (wchar_t *)version);
}

static void refresh_runtime_inventory(struct runtime_settings_state *state)
{
	wchar_t full_path[PATH_BUFFER_SIZE];
	wchar_t version[VERSION_BUFFER_SIZE];
	wchar_t package_version[VERSION_BUFFER_SIZE] = {0};
	wchar_t label[SETTINGS_LABEL_BUFFER_SIZE];
	unsigned int usable_count = 0;
	bool package_version_available = false;
	bool wrong_architecture = false;

	ListView_DeleteAllItems(state->inventory_list);
	if (state->draft_root[0])
		package_version_available =
			get_runtime_package_version(state->draft_root, package_version, VERSION_BUFFER_SIZE);

	for (size_t index = 0; index < RUNTIME_INVENTORY_COUNT; index++) {
		const struct runtime_inventory_descriptor *descriptor = &runtime_inventory[index];
		bool present = false;
		bool usable = false;
		DWORD binary_type;
		const wchar_t *status;

		full_path[0] = L'\0';
		if (state->draft_root[0] &&
		    join_path(full_path, PATH_BUFFER_SIZE, state->draft_root, descriptor->relative_path))
			present = descriptor->directory ? path_is_directory(full_path) : path_is_file(full_path);

		usable = present;
		if (present && descriptor->scanner &&
		    (!GetBinaryTypeW(full_path, &binary_type) || binary_type != SCS_64BIT_BINARY)) {
			usable = false;
			wrong_architecture = true;
		}

		if (usable) {
			status = L"\x2713 Found";
			usable_count++;
		} else if (present) {
			status = L"\x2717 Not 64-bit";
		} else {
			status = L"\x2717 Missing";
		}

		if (!present) {
			copy_path(version, VERSION_BUFFER_SIZE, L"\x2014");
		} else if (descriptor->directory) {
			copy_path(version, VERSION_BUFFER_SIZE, L"Folder");
		} else if (get_file_version(full_path, version, VERSION_BUFFER_SIZE)) {
			/* Use the file's own embedded Windows version when available. */
		} else if (descriptor->package_version_fallback && package_version_available) {
			swprintf(version, VERSION_BUFFER_SIZE, L"%ls (runtime)", package_version);
		} else {
			copy_path(version, VERSION_BUFFER_SIZE, L"Version not embedded");
		}

		insert_inventory_row(state->inventory_list, (int)index, status, descriptor->relative_path, version,
				     usable);
	}

	state->draft_valid = usable_count == RUNTIME_INVENTORY_COUNT;
	state->dirty = !paths_equal(state->draft_root, state->original_root);
	SetWindowTextW(state->path_edit, state->draft_root[0] ? state->draft_root : L"No runtime selected");

	if (package_version_available)
		swprintf(label, SETTINGS_LABEL_BUFFER_SIZE, L"Detected GStreamer release: %ls", package_version);
	else
		copy_path(label, SETTINGS_LABEL_BUFFER_SIZE,
			  L"Detected GStreamer release: Not reported by this installation");
	SetWindowTextW(state->version_label, label);

	if (state->core_was_ready && state->active_root[0] && state->override_active)
		swprintf(label, SETTINGS_LABEL_BUFFER_SIZE,
			 L"Active in this OBS session: %ls (OBS_GSTREAMER_BIN override)", state->active_root);
	else if (state->core_was_ready && state->active_root[0])
		swprintf(label, SETTINGS_LABEL_BUFFER_SIZE, L"Active in this OBS session: %ls", state->active_root);
	else if (state->override_active)
		swprintf(label, SETTINGS_LABEL_BUFFER_SIZE,
			 L"Configuration-only mode; OBS_GSTREAMER_BIN currently points to: %ls", state->override_root);
	else
		copy_path(label, SETTINGS_LABEL_BUFFER_SIZE,
			  L"Active in this OBS session: Not active (configuration-only mode)");
	SetWindowTextW(state->active_label, label);

	if (state->draft_valid)
		swprintf(label, SETTINGS_LABEL_BUFFER_SIZE, L"Ready: %u of %u required components are usable.",
			 usable_count, RUNTIME_INVENTORY_COUNT);
	else if (wrong_architecture)
		swprintf(label, SETTINGS_LABEL_BUFFER_SIZE,
			 L"Not ready: %u of %u components are usable; the plug-in scanner is not 64-bit.", usable_count,
			 RUNTIME_INVENTORY_COUNT);
	else
		swprintf(label, SETTINGS_LABEL_BUFFER_SIZE,
			 L"Not ready: %u of %u required components are usable.", usable_count,
			 RUNTIME_INVENTORY_COUNT);
	SetWindowTextW(state->summary_label, label);
	EnableWindow(state->save_button, state->draft_valid);
	RedrawWindow(state->inventory_list, NULL, NULL, RDW_INVALIDATE | RDW_UPDATENOW);
}

static void initialize_settings_root(struct runtime_settings_state *state)
{
	wchar_t saved_path[PATH_BUFFER_SIZE];
	wchar_t override_candidate[PATH_BUFFER_SIZE];
	wchar_t override_bin[PATH_BUFFER_SIZE];
	wchar_t override_problem[PATH_BUFFER_SIZE];
	wchar_t obs_root[PATH_BUFFER_SIZE];
	wchar_t portable_path[PATH_BUFFER_SIZE];
	bool has_saved_runtime = false;
	bool saved_runtime_valid;

	if (active_runtime_root[0])
		copy_path(state->active_root, PATH_BUFFER_SIZE, active_runtime_root);
	state->core_was_ready = core_ready;
	if (get_environment_value(OBS_GSTREAMER_BIN_ENV, override_candidate, PATH_BUFFER_SIZE) &&
	    accept_runtime_candidate(override_candidate, state->override_root, PATH_BUFFER_SIZE, override_bin,
				     PATH_BUFFER_SIZE, override_problem, PATH_BUFFER_SIZE))
		state->override_active = true;

	saved_runtime_valid = read_saved_runtime(saved_path, PATH_BUFFER_SIZE, &has_saved_runtime);
	if (saved_runtime_valid &&
	    resolve_runtime_root_for_display(saved_path, state->draft_root, PATH_BUFFER_SIZE, state->draft_bin,
					     PATH_BUFFER_SIZE)) {
		state->saved_baseline_valid = true;
		/* The saved choice is the settings baseline, even if its files are now missing. */
	} else if (state->active_root[0] &&
		   resolve_runtime_root_for_display(state->active_root, state->draft_root, PATH_BUFFER_SIZE,
					    state->draft_bin, PATH_BUFFER_SIZE)) {
		/* Fall back to the runtime auto-discovered for this OBS session. */
	} else if (get_obs_root(obs_root, PATH_BUFFER_SIZE) &&
		   join_path(portable_path, PATH_BUFFER_SIZE, obs_root, L"gstreamer") &&
		   resolve_runtime_root_for_display(portable_path, state->draft_root, PATH_BUFFER_SIZE,
					    state->draft_bin, PATH_BUFFER_SIZE)) {
		/* Show the recommended portable location when nothing is configured. */
	} else {
		state->draft_root[0] = L'\0';
		state->draft_bin[0] = L'\0';
	}

	copy_path(state->original_root, PATH_BUFFER_SIZE, state->draft_root);
}

typedef UINT(WINAPI *get_dpi_for_window_t)(HWND window);

static UINT query_window_dpi(HWND window)
{
	HMODULE user_module = GetModuleHandleW(L"user32.dll");
	get_dpi_for_window_t get_dpi = user_module
					      ? (get_dpi_for_window_t)(void *)GetProcAddress(user_module, "GetDpiForWindow")
					      : NULL;
	HDC device_context;
	UINT dpi = 96;

	if (get_dpi && window) {
		dpi = get_dpi(window);
		if (dpi)
			return dpi;
	}

	device_context = GetDC(window);
	if (device_context) {
		int device_dpi = GetDeviceCaps(device_context, LOGPIXELSX);
		if (device_dpi > 0)
			dpi = (UINT)device_dpi;
		ReleaseDC(window, device_context);
	}
	return dpi;
}

static int scale_setting(const struct runtime_settings_state *state, int value)
{
	return MulDiv(value, (int)(state->dpi ? state->dpi : 96), 96);
}

static void size_settings_dialog_for_anchor(struct runtime_settings_state *state, const RECT *anchor_rect)
{
	MONITORINFO monitor_info = {.cbSize = sizeof(monitor_info)};
	RECT work_rect;
	HMONITOR monitor;
	int width;
	int height;
	int x;
	int y;

	monitor = MonitorFromRect(anchor_rect, MONITOR_DEFAULTTONEAREST);
	if (monitor && GetMonitorInfoW(monitor, &monitor_info)) {
		work_rect = monitor_info.rcWork;
	} else {
		work_rect = *anchor_rect;
	}

	width = scale_setting(state, 920);
	height = scale_setting(state, 720);
	state->horizontal_scroll = width > work_rect.right - work_rect.left;
	state->vertical_scroll = height > work_rect.bottom - work_rect.top;
	if (width > work_rect.right - work_rect.left)
		width = work_rect.right - work_rect.left;
	if (height > work_rect.bottom - work_rect.top)
		height = work_rect.bottom - work_rect.top;

	x = anchor_rect->left + ((anchor_rect->right - anchor_rect->left) - width) / 2;
	y = anchor_rect->top + ((anchor_rect->bottom - anchor_rect->top) - height) / 2;
	if (x < work_rect.left)
		x = work_rect.left;
	if (y < work_rect.top)
		y = work_rect.top;
	if (x + width > work_rect.right)
		x = work_rect.right - width;
	if (y + height > work_rect.bottom)
		y = work_rect.bottom - height;

	SetWindowPos(state->dialog, NULL, x, y, width, height, SWP_NOZORDER | SWP_NOACTIVATE);
	ShowScrollBar(state->dialog, SB_HORZ, state->horizontal_scroll);
	ShowScrollBar(state->dialog, SB_VERT, state->vertical_scroll);
}

static void center_settings_dialog(struct runtime_settings_state *state, HWND owner)
{
	RECT owner_rect;

	state->dpi = query_window_dpi(owner ? owner : state->dialog);
	if (!owner || !GetWindowRect(owner, &owner_rect)) {
		owner_rect.left = owner_rect.top = 0;
		owner_rect.right = GetSystemMetrics(SM_CXSCREEN);
		owner_rect.bottom = GetSystemMetrics(SM_CYSCREEN);
	}
	for (unsigned int attempt = 0; attempt < 3; attempt++) {
		state->initial_dpi_changed = false;
		size_settings_dialog_for_anchor(state, &owner_rect);
		if (!state->initial_dpi_changed)
			break;
	}
}

static void configure_settings_scrollbars(struct runtime_settings_state *state)
{
	RECT client_rect;
	SCROLLINFO scroll_info = {
		.cbSize = sizeof(scroll_info),
		.fMask = SIF_RANGE | SIF_PAGE | SIF_POS,
		.nMin = 0,
		.nPos = 0,
	};

	GetClientRect(state->dialog, &client_rect);
	if (state->horizontal_scroll) {
		scroll_info.nMax = state->layout_width - 1;
		scroll_info.nPage = (UINT)client_rect.right;
		SetScrollInfo(state->dialog, SB_HORZ, &scroll_info, TRUE);
	}
	if (state->vertical_scroll) {
		scroll_info.nMax = state->layout_height - 1;
		scroll_info.nPage = (UINT)client_rect.bottom;
		SetScrollInfo(state->dialog, SB_VERT, &scroll_info, TRUE);
	}
}

static void set_settings_scroll_position(struct runtime_settings_state *state, int scroll_bar, int position)
{
	SCROLLINFO scroll_info = {
		.cbSize = sizeof(scroll_info),
		.fMask = SIF_ALL,
	};
	int old_position;
	int maximum_position;
	int movement;

	if (!GetScrollInfo(state->dialog, scroll_bar, &scroll_info))
		return;

	old_position = scroll_info.nPos;
	maximum_position = scroll_info.nMax - (int)scroll_info.nPage + 1;
	if (maximum_position < scroll_info.nMin)
		maximum_position = scroll_info.nMin;
	if (position < scroll_info.nMin)
		position = scroll_info.nMin;
	if (position > maximum_position)
		position = maximum_position;

	scroll_info.fMask = SIF_POS;
	scroll_info.nPos = position;
	SetScrollInfo(state->dialog, scroll_bar, &scroll_info, TRUE);
	GetScrollInfo(state->dialog, scroll_bar, &scroll_info);
	movement = old_position - scroll_info.nPos;
	if (!movement)
		return;

	ScrollWindowEx(state->dialog, scroll_bar == SB_HORZ ? movement : 0,
		       scroll_bar == SB_VERT ? movement : 0, NULL, NULL, NULL, NULL,
		       SW_ERASE | SW_INVALIDATE | SW_SCROLLCHILDREN);
	UpdateWindow(state->dialog);
}

static void handle_settings_scroll(struct runtime_settings_state *state, int scroll_bar, unsigned int command)
{
	SCROLLINFO scroll_info = {
		.cbSize = sizeof(scroll_info),
		.fMask = SIF_ALL,
	};
	int position;

	if (!GetScrollInfo(state->dialog, scroll_bar, &scroll_info))
		return;
	position = scroll_info.nPos;

	switch (command) {
	case SB_LINEUP:
		position -= scale_setting(state, 24);
		break;
	case SB_LINEDOWN:
		position += scale_setting(state, 24);
		break;
	case SB_PAGEUP:
		position -= (int)scroll_info.nPage;
		break;
	case SB_PAGEDOWN:
		position += (int)scroll_info.nPage;
		break;
	case SB_THUMBPOSITION:
	case SB_THUMBTRACK:
		position = scroll_info.nTrackPos;
		break;
	case SB_TOP:
		position = scroll_info.nMin;
		break;
	case SB_BOTTOM:
		position = scroll_info.nMax;
		break;
	default:
		return;
	}

	set_settings_scroll_position(state, scroll_bar, position);
}

static void ensure_settings_control_visible(struct runtime_settings_state *state, HWND control)
{
	RECT control_rect;
	RECT client_rect;
	SCROLLINFO scroll_info = {
		.cbSize = sizeof(scroll_info),
		.fMask = SIF_POS,
	};
	int margin = scale_setting(state, 8);
	int position;

	if (!GetWindowRect(control, &control_rect))
		return;
	MapWindowPoints(HWND_DESKTOP, state->dialog, (POINT *)(void *)&control_rect, 2);
	GetClientRect(state->dialog, &client_rect);

	if (state->vertical_scroll && GetScrollInfo(state->dialog, SB_VERT, &scroll_info)) {
		position = scroll_info.nPos;
		if (control_rect.top < margin)
			position += control_rect.top - margin;
		else if (control_rect.bottom > client_rect.bottom - margin)
			position += control_rect.bottom - (client_rect.bottom - margin);
		set_settings_scroll_position(state, SB_VERT, position);
	}

	if (!GetWindowRect(control, &control_rect))
		return;
	MapWindowPoints(HWND_DESKTOP, state->dialog, (POINT *)(void *)&control_rect, 2);
	if (state->horizontal_scroll && GetScrollInfo(state->dialog, SB_HORZ, &scroll_info)) {
		position = scroll_info.nPos;
		if (control_rect.left < margin)
			position += control_rect.left - margin;
		else if (control_rect.right > client_rect.right - margin)
			position += control_rect.right - (client_rect.right - margin);
		set_settings_scroll_position(state, SB_HORZ, position);
	}
}

static LRESULT CALLBACK settings_control_subclass_proc(HWND control, UINT message, WPARAM w_param, LPARAM l_param,
						UINT_PTR subclass_id, DWORD_PTR reference_data)
{
	struct runtime_settings_state *state = (struct runtime_settings_state *)(void *)reference_data;

	if (message == WM_SETFOCUS && state)
		ensure_settings_control_visible(state, control);
	else if (message == WM_KEYDOWN && state) {
		bool control_scroll = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
		int control_id = GetDlgCtrlID(control);

		if (state->vertical_scroll && control_id != IDC_RUNTIME_INVENTORY) {
			if (w_param == VK_PRIOR) {
				handle_settings_scroll(state, SB_VERT, SB_PAGEUP);
				return 0;
			}
			if (w_param == VK_NEXT) {
				handle_settings_scroll(state, SB_VERT, SB_PAGEDOWN);
				return 0;
			}
			if (control_scroll && w_param == VK_HOME) {
				handle_settings_scroll(state, SB_VERT, SB_TOP);
				return 0;
			}
			if (control_scroll && w_param == VK_END) {
				handle_settings_scroll(state, SB_VERT, SB_BOTTOM);
				return 0;
			}
			if (control_scroll && w_param == VK_UP) {
				handle_settings_scroll(state, SB_VERT, SB_LINEUP);
				return 0;
			}
			if (control_scroll && w_param == VK_DOWN) {
				handle_settings_scroll(state, SB_VERT, SB_LINEDOWN);
				return 0;
			}
		}
		if (state->horizontal_scroll && control_scroll && w_param == VK_LEFT) {
			handle_settings_scroll(state, SB_HORZ, SB_LINEUP);
			return 0;
		}
		if (state->horizontal_scroll && control_scroll && w_param == VK_RIGHT) {
			handle_settings_scroll(state, SB_HORZ, SB_LINEDOWN);
			return 0;
		}
	} else if (message == WM_NCDESTROY) {
		RemoveWindowSubclass(control, settings_control_subclass_proc, subclass_id);
	}

	return DefSubclassProc(control, message, w_param, l_param);
}

static bool subclass_settings_control(struct runtime_settings_state *state, HWND control)
{
	return control && SetWindowSubclass(control, settings_control_subclass_proc, 1, (DWORD_PTR)(void *)state);
}

static bool create_settings_controls(struct runtime_settings_state *state)
{
	RECT client_rect;
	HFONT template_font = (HFONT)SendMessageW(state->dialog, WM_GETFONT, 0, 0);
	HFONT dialog_font;
	LOGFONTW body_log_font = {0};
	LOGFONTW heading_log_font = {0};
	HWND control;
	int margin;
	int content_width;
	int button_y;
	int link_y;
	int installer_y;
	int note_y;
	int list_y;
	int list_height;

	GetClientRect(state->dialog, &client_rect);
	state->layout_width = state->horizontal_scroll ? scale_setting(state, 900) : client_rect.right;
	state->layout_height = state->vertical_scroll ? scale_setting(state, 680) : client_rect.bottom;
	margin = scale_setting(state, 20);
	content_width = state->layout_width - (margin * 2);
	button_y = state->layout_height - scale_setting(state, 48);
	link_y = button_y - scale_setting(state, 42);
	installer_y = link_y - scale_setting(state, 42);
	note_y = installer_y - scale_setting(state, 40);
	list_y = scale_setting(state, 244);
	list_height = note_y - list_y - scale_setting(state, 8);

	if (!template_font || !GetObjectW(template_font, sizeof(body_log_font), &body_log_font)) {
		body_log_font.lfCharSet = DEFAULT_CHARSET;
		body_log_font.lfQuality = CLEARTYPE_QUALITY;
		copy_path(body_log_font.lfFaceName, LF_FACESIZE, L"Segoe UI");
	}
	body_log_font.lfHeight = -MulDiv(9, (int)(state->dpi ? state->dpi : 96), 72);
	body_log_font.lfWidth = 0;
	state->body_font = CreateFontIndirectW(&body_log_font);
	dialog_font = state->body_font ? state->body_font : template_font;
	if (dialog_font)
		SendMessageW(state->dialog, WM_SETFONT, (WPARAM)dialog_font, TRUE);

	heading_log_font = body_log_font;
	if (dialog_font) {
		heading_log_font.lfHeight = -scale_setting(state, 22);
		heading_log_font.lfWeight = FW_SEMIBOLD;
		state->heading_font = CreateFontIndirectW(&heading_log_font);
	}

	control = create_settings_control(
		state->dialog, 0, L"STATIC", L"GStreamer runtime", SS_LEFT, margin, scale_setting(state, 16),
		content_width, scale_setting(state, 28), -1, state->heading_font ? state->heading_font : dialog_font);
	if (!control)
		return false;

	control = create_settings_control(
		state->dialog, 0, L"STATIC",
		L"Recommended: select the runtime root that directly contains bin, lib, and libexec "
		L"(for example, ...\\gstreamer\\1.0\\mingw_x86_64). The outer gstreamer folder or its bin "
		L"folder is also accepted and normalized automatically. Arbitrary subfolders are not searched.",
		SS_LEFT, margin, scale_setting(state, 50), content_width, scale_setting(state, 62), -1,
		dialog_font);
	if (!control)
		return false;

	control = create_settings_control(state->dialog, 0, L"STATIC", L"Selected runtime root:", SS_LEFT, margin,
					  scale_setting(state, 116), content_width, scale_setting(state, 18), -1,
					  dialog_font);
	if (!control)
		return false;

	state->path_edit = create_settings_control(state->dialog, WS_EX_CLIENTEDGE, L"EDIT", L"",
						     ES_AUTOHSCROLL | ES_READONLY | WS_TABSTOP, margin,
						     scale_setting(state, 136), content_width - scale_setting(state, 140),
						     scale_setting(state, 26), IDC_RUNTIME_PATH, dialog_font);
	control = create_settings_control(state->dialog, 0, L"BUTTON", L"Browse...", BS_PUSHBUTTON | WS_TABSTOP,
					  state->layout_width - scale_setting(state, 140), scale_setting(state, 135),
					  scale_setting(state, 120), scale_setting(state, 28), IDC_RUNTIME_BROWSE,
					  dialog_font);
	if (!state->path_edit || !control || !subclass_settings_control(state, state->path_edit) ||
	    !subclass_settings_control(state, control))
		return false;

	state->version_label = create_settings_control(state->dialog, 0, L"STATIC", L"", SS_LEFT, margin,
							 scale_setting(state, 174), content_width,
							 scale_setting(state, 20), IDC_RUNTIME_VERSION, dialog_font);
	state->active_label = create_settings_control(state->dialog, 0, L"STATIC", L"", SS_LEFT, margin,
							scale_setting(state, 196), content_width,
							scale_setting(state, 20), IDC_RUNTIME_ACTIVE, dialog_font);
	state->summary_label = create_settings_control(state->dialog, 0, L"STATIC", L"", SS_LEFT, margin,
							 scale_setting(state, 218), content_width,
							 scale_setting(state, 20), IDC_RUNTIME_SUMMARY, dialog_font);
	if (!state->version_label || !state->active_label || !state->summary_label)
		return false;

	state->inventory_list = create_settings_control(
		state->dialog, WS_EX_CLIENTEDGE, WC_LISTVIEWW, L"",
		LVS_REPORT | LVS_SINGLESEL | LVS_NOSORTHEADER | WS_TABSTOP, margin, list_y, content_width, list_height,
		IDC_RUNTIME_INVENTORY, dialog_font);
	if (!state->inventory_list || !subclass_settings_control(state, state->inventory_list))
		return false;
	ListView_SetExtendedListViewStyle(state->inventory_list,
					  LVS_EX_FULLROWSELECT | LVS_EX_GRIDLINES | LVS_EX_DOUBLEBUFFER);
	insert_inventory_column(state->inventory_list, 0, L"Status", scale_setting(state, 145));
	insert_inventory_column(state->inventory_list, 1, L"Required item",
				content_width - scale_setting(state, 390));
	insert_inventory_column(state->inventory_list, 2, L"Version", scale_setting(state, 240));

	control = create_settings_control(
		state->dialog, 0, L"STATIC",
		L"Some MinGW files do not embed individual Windows versions; \"(runtime)\" uses the detected "
		L"installer package version.",
		SS_LEFT, margin, note_y, content_width, scale_setting(state, 34), -1, dialog_font);
	if (!control)
		return false;

	control = create_settings_control(
		state->dialog, 0, L"STATIC",
		L"OBS-gstreamer requires MinGW x86_64. In setup choose \"Only runtime\". Development headers and "
		L"debug symbols are not required (but installing them will not break the plug-in).",
		SS_LEFT, margin, installer_y, content_width, scale_setting(state, 38), -1, dialog_font);
	if (!control)
		return false;

	control = create_settings_control(
		state->dialog, 0, WC_LINK,
		L"<a href=\"https://gstreamer.freedesktop.org/download/#windows\">Open the official GStreamer "
		L"Windows download page</a>",
		WS_TABSTOP, margin, link_y, content_width, scale_setting(state, 24), IDC_RUNTIME_DOWNLOAD,
		dialog_font);
	if (!control) {
		state->download_is_button = true;
		control = create_settings_control(
			state->dialog, 0, L"BUTTON", L"Open the official GStreamer Windows download page",
			BS_PUSHBUTTON | WS_TABSTOP, margin, link_y, scale_setting(state, 390),
			scale_setting(state, 30), IDC_RUNTIME_DOWNLOAD, dialog_font);
	}
	if (!control || !subclass_settings_control(state, control))
		return false;

	state->save_button = create_settings_control(state->dialog, 0, L"BUTTON", L"Save and Close",
						       BS_DEFPUSHBUTTON | WS_TABSTOP,
						       state->layout_width - scale_setting(state, 300), button_y,
						       scale_setting(state, 135), scale_setting(state, 30), IDOK,
						       dialog_font);
	control = create_settings_control(state->dialog, 0, L"BUTTON", L"Close",
					  BS_PUSHBUTTON | WS_TABSTOP,
					  state->layout_width - scale_setting(state, 155),
					  button_y, scale_setting(state, 135), scale_setting(state, 30), IDCANCEL,
					  dialog_font);
	if (!subclass_settings_control(state, state->save_button) || !subclass_settings_control(state, control))
		return false;
	configure_settings_scrollbars(state);
	state->controls_created = true;
	return true;
}

static void destroy_settings_controls(struct runtime_settings_state *state)
{
	HWND child;

	state->controls_created = false;
	while ((child = GetWindow(state->dialog, GW_CHILD)) != NULL)
		DestroyWindow(child);
	if (state->heading_font) {
		DeleteObject(state->heading_font);
		state->heading_font = NULL;
	}
	if (state->body_font) {
		SendMessageW(state->dialog, WM_SETFONT, 0, FALSE);
		DeleteObject(state->body_font);
		state->body_font = NULL;
	}
	state->path_edit = NULL;
	state->version_label = NULL;
	state->active_label = NULL;
	state->summary_label = NULL;
	state->inventory_list = NULL;
	state->save_button = NULL;
	state->download_is_button = false;
}

static bool recreate_settings_controls_for_dpi(struct runtime_settings_state *state, UINT dpi,
						const RECT *suggested_rect)
{
	HWND focused_control = GetFocus();
	int focused_id = focused_control ? GetDlgCtrlID(focused_control) : 0;

	destroy_settings_controls(state);
	state->dpi = dpi ? dpi : 96;
	size_settings_dialog_for_anchor(state, suggested_rect);
	if (!create_settings_controls(state))
		return false;
	refresh_runtime_inventory(state);
	if (focused_id > 0) {
		focused_control = GetDlgItem(state->dialog, focused_id);
		if (focused_control)
			SetFocus(focused_control);
	}
	return true;
}

static void browse_for_runtime(struct runtime_settings_state *state)
{
	wchar_t selected_path[PATH_BUFFER_SIZE];
	wchar_t selected_root[PATH_BUFFER_SIZE];
	wchar_t selected_bin[PATH_BUFFER_SIZE];
	enum folder_pick_result pick_result =
		pick_runtime_folder(state->dialog, state->draft_root, selected_path, PATH_BUFFER_SIZE);

	if (pick_result == FOLDER_PICK_CANCELLED)
		return;
	if (pick_result == FOLDER_PICK_ERROR) {
		MessageBoxW(state->dialog, L"Windows could not open the folder selector. No setting was changed.",
			    L"OBS-gstreamer settings", MB_OK | MB_ICONERROR);
		return;
	}

	if (!resolve_runtime_root_for_display(selected_path, selected_root, PATH_BUFFER_SIZE, selected_bin,
					      PATH_BUFFER_SIZE)) {
		MessageBoxW(state->dialog, L"The selected folder path could not be read.",
			    L"OBS-gstreamer settings", MB_OK | MB_ICONERROR);
		return;
	}

	copy_path(state->draft_root, PATH_BUFFER_SIZE, selected_root);
	copy_path(state->draft_bin, PATH_BUFFER_SIZE, selected_bin);
	refresh_runtime_inventory(state);
}

static void save_settings_and_close(struct runtime_settings_state *state)
{
	bool setting_needs_write;

	if (!state->draft_valid)
		return;

	setting_needs_write = !state->saved_baseline_valid || state->dirty;
	if (setting_needs_write && !save_runtime(state->draft_root, &state->saved_relative)) {
		MessageBoxW(state->dialog, L"OBS could not save the GStreamer runtime setting.",
			    L"OBS-gstreamer settings", MB_OK | MB_ICONERROR);
		return;
	}

	state->accepted = true;
	state->saved = setting_needs_write;
	state->override_blocks_selected =
		state->override_active && !paths_equal(state->draft_root, state->override_root);
	state->restart_required = !state->core_was_ready || !paths_equal(state->draft_root, state->active_root);
	EndDialog(state->dialog, IDOK);
}

static void open_gstreamer_download_page(HWND owner)
{
	INT_PTR result =
		(INT_PTR)ShellExecuteW(owner, L"open", GSTREAMER_DOWNLOAD_URL, NULL, NULL, SW_SHOWNORMAL);

	if (result <= 32)
		MessageBoxW(owner, L"Windows could not open the GStreamer download page.",
			    L"OBS-gstreamer settings", MB_OK | MB_ICONERROR);
}

static INT_PTR handle_settings_notification(struct runtime_settings_state *state, NMHDR *notification)
{
	if (notification->idFrom == IDC_RUNTIME_DOWNLOAD &&
	    (notification->code == NM_CLICK || notification->code == NM_RETURN)) {
		open_gstreamer_download_page(state->dialog);
		return TRUE;
	}

	if (notification->idFrom == IDC_RUNTIME_INVENTORY && notification->code == NM_CUSTOMDRAW) {
		NMLVCUSTOMDRAW *custom_draw = (NMLVCUSTOMDRAW *)notification;

		if (custom_draw->nmcd.dwDrawStage == CDDS_PREPAINT)
			return CDRF_NOTIFYITEMDRAW;
		if (custom_draw->nmcd.dwDrawStage == CDDS_ITEMPREPAINT)
			return CDRF_NOTIFYSUBITEMDRAW;
		if ((custom_draw->nmcd.dwDrawStage & CDDS_SUBITEM) && custom_draw->iSubItem == 0) {
			custom_draw->clrText = custom_draw->nmcd.lItemlParam ? RGB(0, 128, 0) : RGB(192, 0, 0);
			return CDRF_NEWFONT;
		}
	}

	return 0;
}

static INT_PTR CALLBACK runtime_settings_dialog_proc(HWND dialog, UINT message, WPARAM w_param, LPARAM l_param)
{
	struct runtime_settings_state *state =
		(struct runtime_settings_state *)(void *)GetWindowLongPtrW(dialog, DWLP_USER);

	switch (message) {
	case WM_INITDIALOG:
		state = (struct runtime_settings_state *)(void *)l_param;
		SetWindowLongPtrW(dialog, DWLP_USER, (LONG_PTR)(void *)state);
		state->dialog = dialog;
		center_settings_dialog(state, GetWindow(dialog, GW_OWNER));
		if (!create_settings_controls(state)) {
			MessageBoxW(dialog, L"The settings window could not be created.", L"OBS-gstreamer settings",
				    MB_OK | MB_ICONERROR);
			EndDialog(dialog, IDCANCEL);
			return TRUE;
		}
		refresh_runtime_inventory(state);
		SendMessageW(state->path_edit, EM_SETSEL, 0, 0);
		SetFocus(state->inventory_list);
		return FALSE;

	case WM_DPICHANGED:
		if (state && l_param) {
			RECT suggested_rect = *(const RECT *)(const void *)l_param;
			UINT new_dpi = HIWORD(w_param);

			if (!state->controls_created) {
				state->dpi = new_dpi ? new_dpi : 96;
				state->initial_dpi_changed = true;
				return TRUE;
			}
			if (!recreate_settings_controls_for_dpi(state, new_dpi, &suggested_rect)) {
				MessageBoxW(dialog, L"The settings window could not adjust to the new display scale.",
					    L"OBS-gstreamer settings", MB_OK | MB_ICONERROR);
				EndDialog(dialog, IDCANCEL);
			}
			return TRUE;
		}
		break;

	case WM_COMMAND:
		if (!state)
			return FALSE;
		switch (LOWORD(w_param)) {
		case IDC_RUNTIME_BROWSE:
			if (HIWORD(w_param) == BN_CLICKED)
				browse_for_runtime(state);
			return TRUE;
		case IDC_RUNTIME_DOWNLOAD:
			if (state->download_is_button && HIWORD(w_param) == BN_CLICKED)
				open_gstreamer_download_page(dialog);
			return TRUE;
		case IDOK:
			if (HIWORD(w_param) == BN_CLICKED)
				save_settings_and_close(state);
			return TRUE;
		case IDCANCEL:
			EndDialog(dialog, IDCANCEL);
			return TRUE;
		}
		break;

	case WM_HSCROLL:
		if (state && state->horizontal_scroll) {
			handle_settings_scroll(state, SB_HORZ, LOWORD(w_param));
			return TRUE;
		}
		break;

	case WM_VSCROLL:
		if (state && state->vertical_scroll) {
			handle_settings_scroll(state, SB_VERT, LOWORD(w_param));
			return TRUE;
		}
		break;

	case WM_MOUSEWHEEL:
		if (state && state->vertical_scroll) {
			SCROLLINFO scroll_info = {
				.cbSize = sizeof(scroll_info),
				.fMask = SIF_POS,
			};
			if (GetScrollInfo(dialog, SB_VERT, &scroll_info)) {
				int wheel_delta = GET_WHEEL_DELTA_WPARAM(w_param);
				int movement = MulDiv(wheel_delta, scale_setting(state, 72), WHEEL_DELTA);
				set_settings_scroll_position(state, SB_VERT, scroll_info.nPos - movement);
			}
			return TRUE;
		}
		break;

	case WM_NOTIFY:
		if (state) {
			INT_PTR result = handle_settings_notification(state, (NMHDR *)(void *)l_param);
			if (result) {
				SetWindowLongPtrW(dialog, DWLP_MSGRESULT, result);
				return TRUE;
			}
		}
		break;

	case WM_CTLCOLORSTATIC:
		if (state && (HWND)l_param == state->summary_label) {
			SetTextColor((HDC)w_param, state->draft_valid ? RGB(0, 128, 0) : RGB(192, 0, 0));
			SetBkMode((HDC)w_param, TRANSPARENT);
			return (INT_PTR)GetSysColorBrush(COLOR_3DFACE);
		}
		break;

	case WM_CLOSE:
		EndDialog(dialog, IDCANCEL);
		return TRUE;

	case WM_NCDESTROY:
		if (state && state->heading_font) {
			DeleteObject(state->heading_font);
			state->heading_font = NULL;
		}
		if (state && state->body_font) {
			SendMessageW(dialog, WM_SETFONT, 0, FALSE);
			DeleteObject(state->body_font);
			state->body_font = NULL;
		}
		break;
	}

	return FALSE;
}

static WORD *append_dialog_template_string(WORD *destination, const wchar_t *text)
{
	while (*text)
		*destination++ = (WORD)*text++;
	*destination++ = 0;
	return destination;
}

static DLGTEMPLATE *initialize_settings_dialog_template(union runtime_dialog_template_buffer *buffer)
{
	DLGTEMPLATE *dialog_template = (DLGTEMPLATE *)(void *)buffer->data;
	WORD *template_data;

	ZeroMemory(buffer, sizeof(*buffer));
	dialog_template->style =
		WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_HSCROLL | WS_VSCROLL | DS_MODALFRAME | DS_SETFONT;
	dialog_template->dwExtendedStyle = 0;
	dialog_template->cdit = 0;
	dialog_template->x = 0;
	dialog_template->y = 0;
	dialog_template->cx = 600;
	dialog_template->cy = 460;

	template_data = (WORD *)(dialog_template + 1);
	*template_data++ = 0;
	*template_data++ = 0;
	template_data = append_dialog_template_string(template_data, L"OBS-gstreamer settings");
	*template_data++ = 9;
	append_dialog_template_string(template_data, L"Segoe UI");
	return dialog_template;
}

static HINSTANCE get_bootstrap_instance(void)
{
	HMODULE bootstrap_module = NULL;

	GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
			   (LPCWSTR)(const void *)&runtime_settings_dialog_proc, &bootstrap_module);
	return (HINSTANCE)bootstrap_module;
}

static void runtime_settings_callback(void *private_data)
{
	struct runtime_settings_state state = {0};
	union runtime_dialog_template_buffer template_buffer;
	INITCOMMONCONTROLSEX common_controls = {
		.dwSize = sizeof(common_controls),
		.dwICC = ICC_LISTVIEW_CLASSES,
	};
	HWND owner = get_obs_window();
	DLGTEMPLATE *dialog_template;
	INT_PTR result;

	UNUSED_PARAMETER(private_data);
	if (!InitCommonControlsEx(&common_controls)) {
		MessageBoxW(owner, L"Windows could not initialize the settings controls.", L"OBS-gstreamer settings",
			    MB_OK | MB_ICONERROR);
		return;
	}
	initialize_settings_root(&state);
	dialog_template = initialize_settings_dialog_template(&template_buffer);
	result = DialogBoxIndirectParamW(get_bootstrap_instance(), dialog_template, owner, runtime_settings_dialog_proc,
					 (LPARAM)(void *)&state);
	if (result == -1) {
		log_windows_error("creating the OBS-gstreamer settings window", GetLastError());
		MessageBoxW(owner, L"Windows could not create the OBS-gstreamer settings window.",
			    L"OBS-gstreamer settings", MB_OK | MB_ICONERROR);
		return;
	}

	if (!state.accepted)
		return;

	if (state.saved)
		loader_blog(LOG_INFO, "[obs-gstreamer] saved GStreamer runtime: %ls (%s)", state.draft_root,
			    state.saved_relative ? "portable-relative" : "absolute");
	if (state.override_blocks_selected)
		MessageBoxW(owner,
			    L"The GStreamer location was saved, but OBS_GSTREAMER_BIN currently overrides it.\n\n"
			    L"Remove or update that environment variable, then close and reopen OBS Studio. "
			    L"A Windows restart is not required.",
			    L"GStreamer environment override is active", MB_OK | MB_ICONWARNING);
	else if (state.restart_required)
		MessageBoxW(owner,
			    L"The GStreamer location was saved.\n\nClose and reopen OBS Studio to activate it. "
			    L"A Windows restart is not required.",
			    L"Restart OBS Studio", MB_OK | MB_ICONINFORMATION);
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

	add_tools_menu_item("OBS-gstreamer settings", runtime_settings_callback, NULL);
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
			    "[obs-gstreamer] GStreamer features are inactive. Use Tools > OBS-gstreamer settings, "
			    "then restart OBS.");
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
		    "[obs-gstreamer] Bootstrap loaded in configuration-only mode. Use Tools > OBS-gstreamer "
		    "settings, then restart OBS.");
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
