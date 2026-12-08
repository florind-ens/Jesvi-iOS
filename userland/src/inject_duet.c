/*
 * libredwood-duet.dylib: duetexpertd without the MobileAsset data vault (x1slte, 2026-12-08).
 *
 * duetexpertd (Siri suggestions, the app predictions behind Spotlight and the widgets) calls
 * ATXEnableMobileAssetDataVault() in AppPredictionInternal soon after it starts. That asks for a data
 * vault for "DuetExpertCenterAsset"; this kernel cannot make one, the call returns an error, and the
 * function ends in abort("Failed to initialize datavault for DuetExpertCenterAsset") -- launchd then
 * restarts the daemon and throttles it, for ever.
 *
 * The function takes nothing and returns nothing, so it is made to return at once. Its first four
 * instructions are compared with the 20F66 build's before anything is written: on any other code the
 * library does nothing.
 *
 * Loaded through kern.exec_inject (the inject list in userland/build.sh: "/redwood/lib/libredwood-duet.dylib duetexpertd").
 */
#include <dlfcn.h>
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <os/log.h>
#include <stdint.h>
#include <string.h>

#define FRAMEWORK "/System/Library/PrivateFrameworks/AppPredictionInternal.framework/AppPredictionInternal"

__attribute__((constructor))
static void
duet_start(void)
{
	static const uint32_t head[4] = { 0xd10143ff, 0xa90257f6, 0xa9034ff4, 0xa9047bfd };
	uint32_t *p = dlsym(RTLD_DEFAULT, "ATXEnableMobileAssetDataVault");
	vm_address_t page;

	if (p == NULL && dlopen(FRAMEWORK, RTLD_LAZY) != NULL) {
		p = dlsym(RTLD_DEFAULT, "ATXEnableMobileAssetDataVault");
	}
	if (p == NULL) {
		os_log(OS_LOG_DEFAULT, "redwood-duet: ATXEnableMobileAssetDataVault not found, nothing changed");
		return;
	}
	if (p[0] == 0xd65f03c0) {
		return;                                 /* (already returns at once) */
	}
	if (memcmp(p, head, sizeof(head)) != 0) {
		os_log(OS_LOG_DEFAULT, "redwood-duet: unexpected code at ATXEnableMobileAssetDataVault, nothing changed");
		return;
	}
	page = (vm_address_t)p & ~(vm_address_t)(vm_page_size - 1);
	if (vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) !=
	    KERN_SUCCESS) {
		os_log(OS_LOG_DEFAULT, "redwood-duet: vm_protect failed, nothing changed");
		return;
	}
	p[0] = 0xd65f03c0;                              /* ret */
	vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ | VM_PROT_EXECUTE);
	sys_icache_invalidate(p, sizeof(*p));
	os_log(OS_LOG_DEFAULT, "redwood-duet: ATXEnableMobileAssetDataVault skipped (no data vaults on this kernel)");
}
