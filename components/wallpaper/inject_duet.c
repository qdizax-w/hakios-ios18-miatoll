/*
 * libdarwin-duet.dylib: inside duetexpertd, a data vault for its assets that is always there.
 *
 * duetexpertd tells PosterBoard what the wallpaper gallery has in it (com.apple.proactive.FaceSuggestions.xpc). Moments
 * after its start ATXEnableMobileAssetDataVault() asks MobileAsset for the protected directory of its downloaded assets
 * (ASEnsureDataVault), twice, and ends the program where both fail: "Cannot confirm that data vault exists", as
 * mobileassetd, who makes it, is not among our jobs. PosterBoard waited for a gallery that never came, and "Add New
 * Wallpaper" was an empty sheet (18.7.8 on a miatoll, nine crashes in two minutes). Nothing is downloaded here and the
 * assets are the ones of the system image, so there is nothing for a vault to keep: the call is made one that went well.
 *
 * The caller is in the shared cache and bound to MobileAsset directly, where __interpose does not reach: the function's
 * first words are replaced, as components/island/inject_island.c does, before the program's main().
 */
#include <dlfcn.h>
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <ptrauth.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

static void
say(const char *text)
{
	write(2, text, strlen(text));
}

__attribute__((constructor)) static void
duet_init(void)
{
	/* void ASEnsureDataVault(NSString *assetType, NSError **error): it went well where there is no error */
	static const uint32_t words[3] = {
		0xb4000041,     /* cbz x1, 1f */
		0xf900003f,     /* str xzr, [x1] */
		0xd65f03c0,     /* 1: ret */
	};
	void *at;
	uint64_t where;
	vm_address_t page;
	vm_size_t len;

	(void)dlopen("/System/Library/PrivateFrameworks/MobileAsset.framework/MobileAsset", RTLD_LAZY);
	if ((at = dlsym(RTLD_DEFAULT, "ASEnsureDataVault")) == NULL) {
		say("darwin: duetexpertd: no ASEnsureDataVault: left alone\n");
		return;
	}
	where = (uint64_t)(uintptr_t)ptrauth_strip(at, ptrauth_key_function_pointer);
	page = (vm_address_t)(where & ~(uint64_t)(vm_page_size - 1));
	len = (vm_size_t)(((where + sizeof(words) + vm_page_size - 1) & ~(uint64_t)(vm_page_size - 1)) - page);
	if (vm_protect(mach_task_self(), page, len, FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != KERN_SUCCESS) {
		say("darwin: duetexpertd: ASEnsureDataVault not writable: left alone\n");
		return;
	}
	memcpy((void *)(uintptr_t)where, words, sizeof(words));
	vm_protect(mach_task_self(), page, len, FALSE, VM_PROT_READ | VM_PROT_EXECUTE);
	sys_icache_invalidate((void *)(uintptr_t)where, sizeof(words));
	say("darwin: duetexpertd: its assets' data vault is taken for made\n");
}
