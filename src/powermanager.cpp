#include "powermanager.h"

PowerManager *PowerManager::instance = NULL;

PowerManager::PowerManager(GMenu2X *gmenu2x, uint32_t suspendTimeout, uint32_t powerTimeout):
gmenu2x(gmenu2x), suspendTimeout(suspendTimeout), powerTimeout(powerTimeout) {
	instance = this;
	suspendActive = false;
	suspendPending = false;
	poweroffPending = false;
	paused = false;
	lastActivityTick = SDL_GetTicks();
	suspendStartTick = lastActivityTick;

	// Single persistent 1 Hz timer: NEVER adds/removes timers from inside a callback
	// and NEVER returns 0, completely avoiding SDL 1.2's list_changed zombie timer bug.
	powerTimer = SDL_AddTimer(1000, tickCallback, NULL);
}

PowerManager::~PowerManager() {
	stopDaemon();
	instance = NULL;
}

void PowerManager::stopDaemon() {
	paused = true;
	suspendPending = false;
	poweroffPending = false;
	if (powerTimer != NULL) {
		SDL_RemoveTimer(powerTimer);
		powerTimer = NULL;
	}
}

void PowerManager::setSuspendTimeout(uint32_t suspendTimeout) {
	this->suspendTimeout = suspendTimeout;
	resetSuspendTimer();
}

void PowerManager::setPowerTimeout(uint32_t powerTimeout) {
	this->powerTimeout = powerTimeout;
	resetSuspendTimer();
}

void PowerManager::clearTimer() {
	paused = true;
	suspendPending = false;
	poweroffPending = false;
}

void PowerManager::resetSuspendTimer() {
	lastActivityTick = SDL_GetTicks();
	suspendPending = false;
	poweroffPending = false;
	paused = false;
}

void PowerManager::resetPowerTimer() {
	suspendStartTick = SDL_GetTicks();
	poweroffPending = false;
	paused = false;
}

uint32_t PowerManager::tickCallback(uint32_t interval, void *param) {
	PowerManager *pm = PowerManager::instance;
	if (pm == NULL || pm->paused) return interval;

	uint32_t now = SDL_GetTicks();
	bool canPowerOff = (pm->powerTimeout > 0 && pm->gmenu2x->platform->opk != "linux");

	if (!pm->suspendActive) {
		if (pm->suspendTimeout > 0) {
			uint32_t limitMs = pm->suspendTimeout * 1000U;
			if ((uint32_t)(now - pm->lastActivityTick) >= limitMs) {
				if (!pm->suspendPending) {
					pm->suspendPending = true;
					InputManager::wakeUp(0, NULL);
				}
			}
		} else if (canPowerOff) {
			uint32_t limitMs = pm->powerTimeout * 60000U;
			if ((uint32_t)(now - pm->lastActivityTick) >= limitMs) {
				if (!pm->poweroffPending) {
					pm->poweroffPending = true;
					InputManager::wakeUp(0, NULL);
				}
			}
		}
	} else if (canPowerOff) {
		uint32_t limitMs = pm->powerTimeout * 60000U;
		if ((uint32_t)(now - pm->suspendStartTick) >= limitMs) {
			if (!pm->poweroffPending) {
				pm->poweroffPending = true;
				InputManager::wakeUp(0, NULL);
			}
		}
	}

	return interval;
}

uint32_t PowerManager::doSuspend(uint32_t interval, void *param) {
	PowerManager *pm = PowerManager::instance;
	if (pm == NULL) return 0;

	if (interval > 0) {
		pm->suspendPending = false;
		pm->poweroffPending = false;
		pm->suspendActive = true;
		pm->suspendStartTick = SDL_GetTicks();
		pm->paused = false;
		// True PWM LED off (Kernel+ #12 handles boost-IC wake kick even at backlight=1)
		// and drop CPU safely to 240 MHz via /proc/jz/clock on the main thread.
		pm->gmenu2x->setBacklight(0);
		pm->gmenu2x->platform->setCPU(240);
		return 0;
	}

	pm->suspendActive = false;
	pm->suspendPending = false;
	pm->poweroffPending = false;
	pm->gmenu2x->platform->setCPU(pm->gmenu2x->platform->cpu_menu);
	pm->gmenu2x->setBacklight(max(1, pm->gmenu2x->confInt["backlight"]));
	pm->resetSuspendTimer();
	return 0;
}

uint32_t PowerManager::doPowerOff(uint32_t interval, void *param) {
	system("sync; poweroff");
	return 0;
}
