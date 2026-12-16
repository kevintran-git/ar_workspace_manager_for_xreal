//
// Evicts other processes that hold a glasses HID interface exclusively.
//
// hidapi opens HID interfaces in SEIZE mode on macOS, so only one process can talk to the IMU (or
// MCU) at a time. A second process — a hung older copy of the app or another HID tool — makes every
// open fail with "No handle" until it is found and quit by hand, or the glasses are replugged.
// Instead, when an open fails we look up who has the interface seized and kill them, then retry:
// the most recently started client always wins.
//
// Only clients that opened the interface WITH the seize option are touched. Processes that merely
// have it open non-exclusively (Logi Options+, which opens every HID device; WindowServer) do not
// block us and are left alone, as is anything living in a system directory.
//

#include "device.h"

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/hid/IOHIDKeys.h>
#include <hidapi/hidapi.h>

#include <errno.h>
#include <libproc.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define SEIZE_OPTION 0x1 /* kIOHIDOptionsTypeSeizeDevice */

static bool is_protected_path(const char *path)
{
	static const char *const prefixes[] = {"/System/", "/usr/", "/sbin/", "/bin/", "/Library/Apple/"};
	for (size_t i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); i++)
	{
		if (strncmp(path, prefixes[i], strlen(prefixes[i])) == 0)
		{
			return true;
		}
	}
	return false;
}

/* Parses the "pid 1234, name" string IOKit records for a user client. Returns 0 if unparseable. */
static pid_t creator_pid(io_registry_entry_t client)
{
	pid_t pid = 0;
	CFTypeRef creator = IORegistryEntryCreateCFProperty(client, CFSTR("IOUserClientCreator"), kCFAllocatorDefault, 0);
	if (creator)
	{
		char text[128];
		if (CFGetTypeID(creator) == CFStringGetTypeID() &&
				CFStringGetCString((CFStringRef)creator, text, sizeof(text), kCFStringEncodingUTF8))
		{
			int parsed = 0;
			if (sscanf(text, "pid %d", &parsed) == 1)
			{
				pid = (pid_t)parsed;
			}
		}
		CFRelease(creator);
	}
	return pid;
}

/* True when this user client currently has the interface open with the seize option. */
static bool holds_exclusively(io_registry_entry_t client)
{
	bool exclusive = false;
	CFTypeRef state = IORegistryEntryCreateCFProperty(client, CFSTR("DebugState"), kCFAllocatorDefault, 0);
	if (state)
	{
		if (CFGetTypeID(state) == CFDictionaryGetTypeID())
		{
			CFTypeRef opened = CFDictionaryGetValue((CFDictionaryRef)state, CFSTR("ClientOpened"));
			CFTypeRef options = CFDictionaryGetValue((CFDictionaryRef)state, CFSTR("ClientOptions"));
			int64_t option_bits = 0;
			if (opened && CFGetTypeID(opened) == CFBooleanGetTypeID() && CFBooleanGetValue((CFBooleanRef)opened) &&
					options && CFGetTypeID(options) == CFNumberGetTypeID() &&
					CFNumberGetValue((CFNumberRef)options, kCFNumberSInt64Type, &option_bits))
			{
				exclusive = (option_bits & SEIZE_OPTION) != 0;
			}
		}
		CFRelease(state);
	}
	return exclusive;
}

static void terminate(pid_t pid, const char *name)
{
	fprintf(stderr, "xreal: glasses interface is held exclusively by pid %d (%s) — killing it\n", (int)pid, name);

	if (kill(pid, SIGTERM) != 0)
	{
		fprintf(stderr, "xreal: could not signal pid %d: %s\n", (int)pid, strerror(errno));
		return;
	}
	/* Give it a moment to exit cleanly, then stop asking. */
	for (int i = 0; i < 8; i++)
	{
		usleep(50 * 1000);
		if (kill(pid, 0) != 0)
		{
			return;
		}
	}
	kill(pid, SIGKILL);
}

int device_evict_exclusive_holders(const char *hid_path)
{
	/* hidapi's macOS paths are "DevSrvsID:<IORegistry entry id>". */
	unsigned long long entry_id = 0;
	if (!hid_path || sscanf(hid_path, "DevSrvsID:%llu", &entry_id) != 1)
	{
		return 0;
	}

	io_service_t device = IOServiceGetMatchingService(kIOMainPortDefault, IORegistryEntryIDMatching(entry_id));
	if (device == MACH_PORT_NULL)
	{
		return 0;
	}

	io_iterator_t children = MACH_PORT_NULL;
	if (IORegistryEntryCreateIterator(device, kIOServicePlane, kIORegistryIterateRecursively, &children) != KERN_SUCCESS)
	{
		IOObjectRelease(device);
		return 0;
	}

	int evicted = 0;
	const pid_t self = getpid();
	io_registry_entry_t client;
	while ((client = IOIteratorNext(children)) != MACH_PORT_NULL)
	{
		if (IOObjectConformsTo(client, "IOHIDLibUserClient") && holds_exclusively(client))
		{
			const pid_t pid = creator_pid(client);
			char path[PROC_PIDPATHINFO_MAXSIZE] = "";
			if (pid > 1 && pid != self && proc_pidpath(pid, path, sizeof(path)) > 0 && !is_protected_path(path))
			{
				const char *name = strrchr(path, '/');
				terminate(pid, name ? name + 1 : path);
				evicted++;
			}
		}
		IOObjectRelease(client);
	}

	IOObjectRelease(children);
	IOObjectRelease(device);
	return evicted;
}

hid_device *device_open_path_evicting(const char *hid_path)
{
	hid_device *handle = hid_open_path(hid_path);

	for (int attempt = 0; attempt < 3 && !handle; attempt++)
	{
		if (device_evict_exclusive_holders(hid_path) <= 0)
		{
			break; /* nobody else has it seized — the failure is something eviction can't fix */
		}
		usleep(300 * 1000); /* let the kernel tear down the dead process's user client */
		handle = hid_open_path(hid_path);
	}

	return handle;
}
