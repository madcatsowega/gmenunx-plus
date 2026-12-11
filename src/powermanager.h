#ifndef POWERMANAGER_H
#define POWERMANAGER_H

#include <SDL.h>
#include "gmenu2x.h"

class PowerManager {
public:
	PowerManager(GMenu2X *gmenu2x, uint32_t suspendTimeout, uint32_t powerTimeout);
	~PowerManager();
	void setSuspendTimeout(uint32_t suspendTimeout);
	void setPowerTimeout(uint32_t powerTimeout);
	void clearTimer();
	void resetSuspendTimer();
	void resetPowerTimer();
	void stopDaemon();
	static uint32_t doSuspend(uint32_t interval, void *param = NULL);
	static uint32_t doPowerOff(uint32_t interval, void *param = NULL);
	volatile bool suspendActive = false;
	volatile bool suspendPending = false;
	volatile bool poweroffPending = false;
	SDL_TimerID powerTimer = NULL;

private:
	static uint32_t tickCallback(uint32_t interval, void *param);
	GMenu2X *gmenu2x;
	volatile uint32_t suspendTimeout, powerTimeout;
	volatile uint32_t lastActivityTick = 0;
	volatile uint32_t suspendStartTick = 0;
	volatile bool paused = false;
	static PowerManager *instance;
};

#endif
