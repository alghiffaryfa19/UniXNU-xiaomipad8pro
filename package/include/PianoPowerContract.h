// SPDX-License-Identifier: GPL-2.0-or-later
// The piano power contract: what a native piano driver does for system sleep and idle, and what the kernel offers it
// (k27 0061 piano-cpuidle, 0062 piano-sleep = suspend-to-idle). docs/power.md §4 is the reference, with the list of what each
// driver adds; this header is its code side. Include it as <PianoPowerContract.h> (tooling/k27/build-native-kext.py puts
// package/include on every kext's include path).
//
// The sequence a driver sees (docs/power.md §3):
//   1. IOPMrootDomain decides to sleep (idle, Apple menu, lid via PianoKeyboard, power key via PianoInput, piano-sleep-test).
//   2. kIOMessageSystemWillSleep to interested clients; then every driver in the power tree gets setPowerState(kOff) and
//      acknowledges (here: returns kIOPMAckImplied once done, synchronously, within 1 s).
//   3. The kernel freezes: every CPU parked, no thread runs, no polling thread wakes, nothing of the driver runs at all until
//      the wake. mach_absolute_time() does not advance across it (as on a Mac), so the driver's timeouts and deadlines are
//      not consumed by the time asleep; hardware that changed meanwhile (cover, USB-C, charger) must be read again on wake.
//   4. The kernel itself polls the wake sources (power key, cover opening, keyboard status line, USB-C, a timer): a driver
//      arms nothing, except PianoKeyboard's gpio95 latch (below). The power key press that woke the tablet is held by the
//      kernel until released, so PianoInput sees no press.
//   5. setPowerState(kOn) for every driver, then kIOMessageSystemHasPoweredOn; a full wake (display on).
//
// What kOff means (each driver, for what it owns; PianoA830: below, "Votes other blocks depend on"): no activity that costs power
// (panel and backlight off, touch and keyboard scanning stopped, GPU in slumber, links in their low-power state), and every RPMh
// vote, interconnect bandwidth vote, clock
// and GDSC the driver holds released or at its floor: the APPS RSC replays its sleep set only when the CPU subsystem goes
// down, so any active vote left in place keeps CX and DDR up for the whole sleep (Ubuntu's v0.8.0 list; docs/ubuntu-history/
// kernel.md §2.1). Never touch a register block whose clocks the driver just gated (DWC3's QSCRATCH with the glue clocks off
// resets the SoC). Interrupts a driver enabled at the GIC: disabled in kOff unless they are its wake line.
#ifndef PIANO_POWER_CONTRACT_H
#define PIANO_POWER_CONTRACT_H

#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSBoolean.h>
#include <IOKit/IOMessage.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include "PianoDarkIdle.h"

extern "C" {
// k27 0061/0062 (osfmk/arm64/piano_pm.c). The KC builder resolves these by name in the kernel: a kext that calls them links
// only against a kernel with 0061 (the latency hold) or 0062 (the rest), which tooling/k27/build-native-image.sh pins.

// While held, no CPU idle state slower than MAX_EXIT_US to leave is entered. PianoTouch's DMA (GPI) SPI reads: hold 2000 for
// the transfer (Linux holds the same around each GPI message: the CPU subsystem state's 4400 us exit stalls the DMA and
// washes out a frame). Returns a handle, -1 when all 8 slots are taken (then go on without one). Any context.
int piano_cpuidle_latency_hold(uint32_t max_exit_us);
void piano_cpuidle_latency_release(int handle);

// piano-sleep=1: system sleep is suspend-to-idle (false: the ADT's sleep-disabled holds and macOS never sleeps).
bool piano_sleep_enabled(void);
// The last wake's source, as a name ("power-key", "lid", "usb", "volume-down", "timer", "irq", "keyboard", "aborted"; with 0064
// "cancelled": a driver cancelled the suspend).
int piano_s2idle_last_reason(void);
const char *piano_s2idle_reason_name(int reason);
}

namespace pianopower {

enum : unsigned long { kOff = 0, kOn = 1, kStateCount = 2 };

// The two states every piano driver registers: kOff (nothing it owns powered or voted) and kOn (usable; needs the system on).
inline IOPMPowerState *
powerStates()
{
	static IOPMPowerState states[kStateCount] = {
		{ kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
		{ kIOPMPowerStateVersion1, kIOPMPowerOn | kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
	};
	return states;
}

// In start(), once the hardware is up: joins the power tree where the platform expert puts the provider (as NativeGopDisplay
// does) and asks for kOn, so that IOPMrootDomain takes the driver down before a sleep and up after it. PMstop() in stop().
inline IOReturn
join(IOService *driver)
{
	driver->PMinit();
	IOService::getPlatform()->PMRegisterDevice(driver->getProvider(), driver);
	IOReturn r = driver->registerPowerDriver(driver, powerStates(), kStateCount);
	if (r == kIOReturnSuccess) {
		driver->changePowerStateTo(kOn);
	}
	return r;
}

// A driver whose kOff/kOn takes longer than 1 s returns the worst case in microseconds from setPowerState instead of
// kIOPMAckImplied and calls acknowledgeSetPowerState() when done (at most 30 s, or IOPMrootDomain's watchdog fires).
constexpr IOReturn kAckNow = kIOPMAckImplied;

// Votes other blocks depend on (2026-11-11, PianoA830's piano-gpu-suspend=1): the GPU's host CX/MX/DDR votes on apps DRV-2 are the
// only HLOS votes for those resources (UFS, the display and the CPU have none of their own), and the power tree's drivers go down in
// no fixed order. So PianoA830 powers the GPU down in its kOff and lowers those votes only in an IOPlatformSleepAction (IOCPUSleepKernel's
// PreSleep, after every driver of the power tree acknowledged kOff), puts them back in its IOPlatformWakeAction (PostResume, before any
// driver's kOn), and keeps CX/MX at NOM_L1 unless told otherwise (piano-gpu-suspend-rails): a driver that needs CX while suspended is
// covered by that floor; at 0 the rails' votes go and only blocks already off in their kOff are safe.
// Refusing a suspend: a driver that cannot go down puts itself back up as it was (never half down: no gated clock with its users still
// running, no vote dropped that its hardware still needs) and acknowledges; the suspend goes on without its saving (PianoA830 does so
// and stops taking part for the boot after a failed entry). With k27 0064 and piano-sleep-cancel=1 it may also cancel the whole suspend
// (cancelSystemSleep below, from its kOff or its PreSleep platform action): nothing is suspended, PostResume and every driver's kOn
// follow at once (a normal wake, reason "piano.cancelled"). Only for a state the system must not sleep in (a disk link that would not
// come back, data not yet safe), not for a lost saving: a cancelled sleep costs the whole suspend.

// The display's scanout (who reads the framebuffer from DDR while suspended): stopped only when PianoDpu's panel slice put the panel to
// sleep with the timing engines stopped (its "piano-dpu-panel" property "asleep", and piano-dpu-panel-engines not 0); running when the
// slice is there and awake, or PianoDpu says so with a "piano-display-scanout" boolean (preferred when present: true while an engine
// fetches); unknown without PianoDpu's slice: the boot framebuffer then scans as ABL left it, so treat unknown as running.
enum class Scanout : uint8_t { unknown = 0, running = 1, stopped = 2 };

inline Scanout
displayScanout(IOService *dpu)
{
	if (dpu == nullptr) {
		return Scanout::unknown;
	}
	if (OSBoolean *b = OSDynamicCast(OSBoolean, dpu->getProperty("piano-display-scanout"))) {
		return b->isTrue() ? Scanout::running : Scanout::stopped;
	}
	OSString *panel = OSDynamicCast(OSString, dpu->getProperty("piano-dpu-panel"));
	if (panel == nullptr) {
		return Scanout::unknown;
	}
	if (!panel->isEqualTo("asleep")) {
		return Scanout::running;
	}
	uint32_t engines = 1;
	if (!PE_parse_boot_argn("piano-dpu-panel-engines", &engines, sizeof(engines))) {
		engines = 1;
	}
	return engines != 0 ? Scanout::stopped : Scanout::running;
}

// The LLCC ISLAND1 slice (SCID 12) as CX collapse needs it (reserved ways 0x7fffffff, no bonus ways; docs/power.md §3.6): PianoA830
// owns the LLCC. It reads the slice at every GPU boot and programs it with piano-llcc-island=1; this asks it, reading the two words
// again (lock-free, any thread). False without PianoA830 or before its first reading. PianoAudio's release of the LPASS votes waits
// for it; k27 0061/0062 read the slice themselves at boot (their own probe, before any kext) and do not see a later programming
// unless 0064's piano-llcc-island-live=1 is set (then they read the two words again at each ss3 decision).
inline bool
llccIslandReady()
{
	IOService *a830 = IOService::copyMatchingService(IOService::serviceMatching("PianoA830"));
	if (a830 == nullptr) {
		return false;
	}
	bool ready = false;
	const IOReturn r = a830->callPlatformFunction("piano-llcc-island-ready", false, &ready, nullptr, nullptr, nullptr);
	a830->release();
	return r == kIOReturnSuccess && ready;
}

// k27 0064: cancel the system sleep in progress (piano-sleep-cancel=1; docs/power.md §3.7). From the driver's kOff (setPowerState) or
// its IOPlatformSleepAction (PreSleep), thread context; WHO (its class name is fine, at most 31 bytes shown) and WHY (at most 95) go to
// the console. Through IOPMrootDomain's platform function, so a kext calling it links with any kernel: kIOReturnSuccess this suspend
// will not happen (asked now or by an earlier driver); kIOReturnUnsupported refused (piano-sleep-cancel=0, no piano-sleep, or a kernel
// before 0064): the sleep goes on, so the driver must still be in a state it can sleep in; kIOReturnNotReady no system sleep in
// progress; kIOReturnBusy too late.
inline IOReturn
cancelSystemSleep(const char *who, const char *why)
{
	IOService *root = IOService::getPMRootDomain();
	if (root == nullptr) {
		return kIOReturnNotReady;
	}
	return root->callPlatformFunction("piano-sleep-cancel", false, const_cast<char *>(who), const_cast<char *>(why), nullptr, nullptr);
}

// ---- piano-dark-idle (2026-11-29): the display-off mode every driver follows (PianoDarkIdle.h has the design and the numbers) ------
// NativeGopDisplay (the panel's instance) owns the mode: the boot argument piano-dark-idle=MASK (default 0), the root sysctl
// machdep.piano_dark_idle and the read-only machdep.piano_dark_idle_state, and one pianodark::Block in its own memory, handed to the
// drivers by its platform function kDarkIdleBlockFunction. It turns its display-power message into the block's `dark` (set when the
// display goes off, cleared at the pre-lit point before PianoDpu's up-switch and the backlight) and messages kDarkIdleKey
// (kIOMessageServicePropertyChange, as the display-power message) whenever a driver has something to do.
//
// A driver keeps one DarkIdle for its slot, calls start() once (thread context, after its own setup) and, on its own thread (or in the
// callback, for a driver whose branch is a few words), follows next():
//     switch (dark.next()) {
//       case pianodark::Action::enter: if (dark.enterBegin()) { <dark branch>; if (!dark.enterEnd()) { <lit branch>; dark.leaveDone(); } } break;
//       case pianodark::Action::leave: <lit branch>; dark.leaveDone(); break;
//       default: break;
//     }
// and says what it did with did(). The callback runs in the sender's context (NativeGopDisplay's gated power change, or the sysctl
// writer): the rules of PianoDisplayFollow.h (record, wake a thread; never block, never call NativeGopDisplay). At the pre-lit point
// NativeGopDisplay waits pianodark::kLitWaitMs at most for every leaving slot but PianoDpu's: a driver reports lit (leaveDone) only once
// its lit state is in force. Lock-free reads from any context: active() (its bit armed and the display dark; displayDark() below).
constexpr const char *kDarkIdleBlockFunction = "PianoDarkIdleBlock";
constexpr const char *kDarkIdleKey = "piano-dark-idle";
constexpr const char *kGpuScanoutFunction = "piano-gpu-scanout-raise";

// The clock of the block's times (the owner's and every driver's): uptime in microseconds.
inline uint64_t darkIdleNowUs()
{
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000;
}

class DarkIdle {
public:
	using Callback = void (*)(void *context);

	// Once, thread context: follows NativeGopDisplay's panel instance (its publication, then its messages). False when nothing could
	// be set up: active() then stays false (the driver behaves as lit, as without the mode).
	bool
	start(uint32_t slot, Callback callback, void *context)
	{
		if (notifier_ != nullptr || slot >= pianodark::kSlots) {
			return notifier_ != nullptr;
		}
		slot_ = slot;
		callback_ = callback;
		context_ = context;
		OSDictionary *match = IOService::serviceMatching("NativeGopDisplay");
		if (match == nullptr) {
			return false;
		}
		notifier_ = IOService::addMatchingNotification(gIOPublishNotification, match, &DarkIdle::published, this, nullptr);
		match->release();
		return notifier_ != nullptr;
	}

	void stop()
	{
		if (notifier_) notifier_->remove();
		if (interest_) interest_->remove();
		notifier_ = interest_ = nullptr;
		if (auto *b = block()) {
			pianodark::store(b->slots[slot_].registered, 0);
			leaveDone();
			__atomic_store_n(&block_, nullptr, __ATOMIC_RELEASE);
		}
	}

	pianodark::Block *block() const { return __atomic_load_n(&block_, __ATOMIC_ACQUIRE); }
	bool ready() const { return block() != nullptr; }
	uint32_t slot() const { return slot_; }
	// This driver's bit armed and the display dark (its dark branch is wanted).
	bool active() const
	{
		pianodark::Block *b = block();
		return b != nullptr && pianodark::wanted(*b, slot_);
	}
	bool displayDark() const
	{
		pianodark::Block *b = block();
		return b != nullptr && pianodark::load(b->dark) != 0;
	}
	uint32_t mask() const
	{
		pianodark::Block *b = block();
		return b != nullptr ? pianodark::load(b->mask) : 0u;
	}
	uint32_t phase() const
	{
		pianodark::Block *b = block();
		return b != nullptr ? pianodark::load(b->slots[slot_].phase) : uint32_t(pianodark::kLit);
	}
	pianodark::Action next() const
	{
		pianodark::Block *b = block();
		return b != nullptr ? pianodark::next(*b, slot_) : pianodark::Action::none;
	}
	bool enterBegin()
	{
		pianodark::Block *b = block();
		return b != nullptr && pianodark::enterBegin(*b, slot_);
	}
	bool enterEnd()
	{
		pianodark::Block *b = block();
		return b != nullptr && pianodark::enterEnd(*b, slot_, darkIdleNowUs() / 1000);
	}
	void leaveDone()
	{
		if (pianodark::Block *b = block()) {
			pianodark::leaveDone(*b, slot_, darkIdleNowUs());
		}
	}
	void value(uint32_t v)
	{
		if (pianodark::Block *b = block()) {
			pianodark::store(b->slots[slot_].value, v);
		}
	}
	void did(const char *fmt, ...) __attribute__((format(printf, 2, 3)))
	{
		pianodark::Block *b = block();
		if (b == nullptr) {
			return;
		}
		va_list ap;
		va_start(ap, fmt);
		pianodark::didv(*b, slot_, fmt, ap);
		va_end(ap);
	}

	// PianoDpu, before any switch to a faster scan-out (thread context, no lock held): the GPU's host DDR vote, which may follow a dark
	// scan-out's floor (bit 1), is raised for HZ first, synchronously (PianoA830's kGpuScanoutFunction). Success also without PianoA830
	// (then nothing votes below the lit floor). The service is looked up once and kept.
	static IOReturn
	scanoutRaise(unsigned hz)
	{
		static IOService *gpu;
		IOService *g = __atomic_load_n(&gpu, __ATOMIC_ACQUIRE);
		if (g == nullptr) {
			OSDictionary *match = IOService::serviceMatching("PianoA830");
			IOService *found = match != nullptr ? IOService::copyMatchingService(match) : nullptr;
			OSSafeReleaseNULL(match);
			if (found == nullptr) {
				return kIOReturnSuccess;
			}
			IOService *expected = nullptr;
			if (!__atomic_compare_exchange_n(&gpu, &expected, found, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
				found->release();
				found = expected;
			}
			g = found;
		}
		const IOReturn r = g->callPlatformFunction(kGpuScanoutFunction, false, reinterpret_cast<void *>(uintptr_t(hz)), nullptr, nullptr,
		    nullptr);
		return r == kIOReturnUnsupported ? kIOReturnSuccess : r;
	}

private:
	static bool
	published(void *target, void *, IOService *service, IONotifier *)
	{
		static_cast<DarkIdle *>(target)->adopt(service);
		return true;
	}

	static IOReturn
	interest(void *target, void *, UInt32 type, IOService *, void *arg, vm_size_t)
	{
		if (type != kIOMessageServicePropertyChange) {
			return kIOReturnUnsupported;
		}
		const char *name = static_cast<const char *>(arg);
		if (name == nullptr || strcmp(name, kDarkIdleKey) != 0) {
			return kIOReturnSuccess;
		}
		DarkIdle *self = static_cast<DarkIdle *>(target);
		if (self->block() != nullptr && self->callback_ != nullptr) {
			self->callback_(self->context_);
		}
		return kIOReturnSuccess;
	}

	// The panel's instance hands out the block (D6's RAM-backed instance answers Unsupported). Interest first, then the block, then one
	// callback so the driver looks at once (the display may be dark already).
	void
	adopt(IOService *service)
	{
		if (block() != nullptr) {
			return;
		}
		pianodark::Block *b = nullptr;
		if (service->callPlatformFunction(kDarkIdleBlockFunction, false, &b, nullptr, nullptr, nullptr) != kIOReturnSuccess ||
		    !pianodark::valid(b)) {
			return;
		}
		interest_ = service->registerInterest(gIOGeneralInterest, &DarkIdle::interest, this, nullptr);
		if (interest_ == nullptr) {
			return;
		}
		pianodark::attach(*b, slot_);
		__atomic_store_n(&block_, b, __ATOMIC_RELEASE);
		if (callback_ != nullptr) {
			callback_(context_);
		}
	}

	IONotifier *notifier_ = nullptr, *interest_ = nullptr;
	pianodark::Block *block_ = nullptr;
	Callback callback_ = nullptr;
	void *context_ = nullptr;
	uint32_t slot_ = 0;
};

// A timer-only client uses the owner's current bit directly. Its callback
// interrupts the old wait so the worker can compute its next deadline again.
class DarkPoller {
public:
	void start(uint32_t slot, DarkIdle::Callback kick, void *context)
	{
		kick_ = kick;
		context_ = context;
		idle_.start(slot, &DarkPoller::changed, this);
	}

	bool active() const { return idle_.active(); }
	void stop() { idle_.stop(); }

private:
	static void changed(void *context)
	{
		auto &self = *static_cast<DarkPoller *>(context);
		switch (self.idle_.next()) {
		case pianodark::Action::enter:
			if (!self.idle_.enterBegin()) break;
			if (!self.idle_.enterEnd()) self.idle_.leaveDone();
			self.kick_(self.context_);
			break;
		case pianodark::Action::leave:
			self.kick_(self.context_);
			self.idle_.leaveDone();
			break;
		case pianodark::Action::none: break;
		}
	}

	DarkIdle idle_;
	DarkIdle::Callback kick_ = nullptr;
	void *context_ = nullptr;
};

// The display-off mode for this driver: its bit armed and NativeGopDisplay's display dark (from its display-power message).
inline bool
displayDark(const DarkIdle &d)
{
	return d.active();
}

// The keyboard's wake line (PianoKeyboard): before acknowledging kOff with the cover open, set TLMM gpio95 INTR_CFG to latch
// rising edges (raw status, bit 4; detection edge, polarity high; enable bit 0 clear: nothing reaches the GIC) and clear its
// INTR_STATUS; the kernel then wakes on the latch (piano-sleep-wake bit 16). Clear INTR_STATUS again in kOn. Never gpio97.
constexpr uint32_t kKeyboardWakeGpio = 95;

} // namespace pianopower

#endif
