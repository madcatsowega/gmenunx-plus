/***************************************************************************
 *   Copyright (C) 2006 by Massimiliano Torromeo   *
 *   massimiliano.torromeo@gmail.com   *
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 *   This program is distributed in the hope that it will be useful,       *
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of        *
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the         *
 *   GNU General Public License for more details.                          *
 *                                                                         *
 *   You should have received a copy of the GNU General Public License     *
 *   along with this program; if not, write to the                         *
 *   Free Software Foundation, Inc.,                                       *
 *   59 Temple Place - Suite 330, Boston, MA  02111-1307, USA.             *
 ***************************************************************************/

#include "debug.h"
#include "inputmanager.h"
#include "utilities.h"
#include "gmenu2x.h"
#include <fstream>
using std::ifstream;

enum InputManagerMappingTypes {
	MAPPING_TYPE_BUTTON,
	MAPPING_TYPE_AXIS,
	MAPPING_TYPE_KEYPRESS
};

static SDL_TimerID timer = NULL;
static SDL_TimerID hardwareMonitorTimer = NULL;
uint8_t *keystate = SDL_GetKeyState(NULL);
static uint32_t lastKeyDownTick[SDLK_LAST] = {0};
static uint32_t nextRepeatTick = 0;
static const uint32_t KEY_DEBOUNCE_MS = 60;
static uint32_t _hardwareMonitor(unsigned int interval = 0, void *param = NULL) {
	if (!GMenu2X::instance || !GMenu2X::instance->input) return interval ? interval : 1000;
	return GMenu2X::instance->input->hardwareMonitor();
}
static uint32_t keyRepeatTick(uint32_t interval, void *param) {
	timer = NULL;
	SDL_Event event;
	event.type = SDL_USEREVENT;
	event.user.code = WAKE_UP;
	event.user.data1 = (void*)1; // genuine key-repeat tick (NOT a UI redraw)
	event.user.data2 = NULL;
	SDL_PushEvent(&event);
	return 0;
}

InputManager::InputManager(GMenu2X *gmenu2x, string conffile):
gmenu2x(gmenu2x) {
	setActionsCount(NUM_ACTIONS);
	initJoysticks(false);
	initHardwareInput();
	SDL_EnableKeyRepeat(0, 0);

	hardwareMonitorTimer = SDL_AddTimer(1000, _hardwareMonitor, NULL);

	if (!file_exists(conffile)) {
		INFO("File not found: %s. Using default values.", conffile.c_str());
		conffile = data_path("input.conf");
	}

	ifstream f(conffile, std::ios_base::in);
	if (!f.is_open()) {
		ERROR("Could not open %s", conffile.c_str());
		return;
	}

	int action, linenum = 0;
	string line, name, value;
	string::size_type pos;
	vector<string> values;

	for (uint32_t x = UDC_CONNECT; x < NUM_ACTIONS; x++) {
		InputMap map;
		map.type = MAPPING_TYPE_KEYPRESS;
		map.value = x - UDC_CONNECT + SDLK_WORLD_0;
		actions[x].maplist.push_back(map);
	}

	while (getline(f, line, '\n')) {
		linenum++;
		pos = line.find("=");
		name = trim(line.substr(0, pos));
		value = trim(line.substr(pos + 1));

		if (name == "up")                action = UP;
		else if (name == "down")         action = DOWN;
		else if (name == "left")         action = LEFT;
		else if (name == "right")        action = RIGHT;
		else if (name == "modifier")     action = MODIFIER;
		else if (name == "confirm")      action = CONFIRM;
		else if (name == "cancel")       action = CANCEL;
		else if (name == "manual")       action = MANUAL;
		else if (name == "dec")          action = DEC;
		else if (name == "inc")          action = INC;
		else if (name == "section_prev") action = SECTION_PREV;
		else if (name == "section_next") action = SECTION_NEXT;
		else if (name == "pageup")       action = PAGEUP;
		else if (name == "pagedown")     action = PAGEDOWN;
		else if (name == "settings")     action = SETTINGS;
		else if (name == "volup")        action = VOLUP;
		else if (name == "voldown")      action = VOLDOWN;
		else if (name == "backlight")    action = BACKLIGHT;
		else if (name == "power")        action = POWER;
		else if (name == "menu")         action = MENU;
		else {
			ERROR("%s:%d Unknown action '%s'.", conffile.c_str(), linenum, name.c_str());
			continue;
		}

		split(values, value, ",");
		if (values.size() >= 2) {
			if (values[0] == "joystickbutton" && values.size() == 3) {
				InputMap map;
				map.type = MAPPING_TYPE_BUTTON;
				map.num = atoi(values[1].c_str());
				map.value = atoi(values[2].c_str());
				map.treshold = 0;
				actions[action].maplist.push_back(map);
				// INFO("ADDING: joystickbutton %d  %d ", map.num, map.value);
			} else if (values[0] == "joystickaxis" && values.size() == 4) {
				InputMap map;
				map.type = MAPPING_TYPE_AXIS;
				map.num = atoi(values[1].c_str());
				map.value = atoi(values[2].c_str());
				map.treshold = atoi(values[3].c_str());
				actions[action].maplist.push_back(map);
			} else if (values[0] == "keyboard") {
				InputMap map;
				map.type = MAPPING_TYPE_KEYPRESS;
				map.value = atoi(values[1].c_str());
				actions[action].maplist.push_back(map);
			} else {
				ERROR("%s:%d Invalid syntax or unsupported mapping type '%s'.", conffile.c_str(), linenum, value.c_str());
				continue;
			}

		} else {
			ERROR("%s:%d Every definition must have at least 2 values (%s).", conffile.c_str(), linenum, value.c_str());
			continue;
		}
	}
	f.close();
}

void InputManager::stopTimers() {
	if (timer) { SDL_RemoveTimer(timer); timer = NULL; }
	if (hardwareMonitorTimer) { SDL_RemoveTimer(hardwareMonitorTimer); hardwareMonitorTimer = NULL; }
}

InputManager::~InputManager() {
	stopTimers();
	for (uint32_t x = 0; x < joysticks.size(); x++)
		if (SDL_JoystickOpened(x))
			SDL_JoystickClose(joysticks[x]);
}

void InputManager::initJoysticks(bool reinit) {
	if (reinit) {
		SDL_QuitSubSystem(SDL_INIT_JOYSTICK);
		SDL_InitSubSystem(SDL_INIT_JOYSTICK);
	}

	joysticks.clear();
	int nj = SDL_NumJoysticks();
	INFO("%d joysticks found", nj);
	for (int x = 0; x < nj; x++) {
		SDL_Joystick *joy = SDL_JoystickOpen(x);
		if (joy) {
			INFO("Initialized joystick: '%s'", SDL_JoystickName(x));
			joysticks.push_back(joy);
		}
		else WARNING("Failed to initialize joystick: %i", x);
	}
}

void InputManager::setActionsCount(int count) {
	actions.clear();
	for (int x = 0; x < count; x++) {
		InputManagerAction action;
		action.active = false;
		action.interval = 150;
		actions.push_back(action);
	}
}

bool InputManager::update(bool wait) {
	bool anyactions = false;
	uint32_t x;
	SDL_Event event;

	SDL_JoystickUpdate();

	if (wait) SDL_WaitEvent(&event);
	else if (!SDL_PollEvent(&event)) return false;

	if (timer && (event.type == SDL_JOYAXISMOTION || event.type == SDL_JOYHATMOTION)) {
		dropEvents(false);
		return false;
	}

	// Pure UI redraw wake-ups (e.g. 50ms marquee scroll, section/icon timers)
	// must NEVER trigger held keys or cancel the key-repeat timer!
	if (event.type == SDL_USEREVENT && event.user.code == WAKE_UP && event.user.data1 == NULL) {
		dropEvents(false);
		return true;
	}

	dropEvents();

	x = event.key.keysym.sym;
	if (!x) x = event.key.keysym.scancode;

	bool isKeyUp = false;
	bool isFreshPress = false;
	bool isKeyRepeat = false;

	switch (event.type) {
		case SDL_KEYDOWN: {
			uint32_t now = SDL_GetTicks();
			if (x < SDLK_LAST) {
				if (now - lastKeyDownTick[x] < KEY_DEBOUNCE_MS) {
					return false; // filter mechanical GPIO switch bounce
				}
				lastKeyDownTick[x] = now;
			}
			keystate[x] = true;
			isFreshPress = true;
			break;
		}
		case SDL_KEYUP:
			keystate[x] = false;
			isKeyUp = true;
			break;
		case SDL_USEREVENT:
			if (event.user.code == WAKE_UP && event.user.data1 == (void*)1) {
				// Guard against stale queued repeat events firing early
				if ((int32_t)(SDL_GetTicks() - nextRepeatTick) < -15) {
					return false;
				}
				isKeyRepeat = true;
				anyactions = true;
			}
			break;
	}

	int active = -1;
	for (x = 0; x < actions.size(); x++) {
		actions[x].active = scanAction(x);
		if (actions[x].active) {
			if (!isKeyUp) {
				memcpy(input_combo, input_combo + 1, sizeof(input_combo) - 1); input_combo[sizeof(input_combo) - 1] = x; // eegg
				anyactions = true;
			}
			active = x;
		}
	}

	// Never trigger navigation actions on a key release event,
	// but always update actions[x].active above so hold loops terminate cleanly.
	if (isKeyUp) {
		if (active < 0 && timer) {
			SDL_RemoveTimer(timer);
			timer = NULL;
		}
		return false;
	}

	if (active >= 0 && active < UDC_CONNECT && (isFreshPress || isKeyRepeat)) {
		if (timer) { SDL_RemoveTimer(timer); timer = NULL; }
		// Two-stage hold repeat: comfortable initial delay on fresh press so taps
		// never double-step, then snappy repeat while held.
		int delay = actions[active].interval;
		if (isFreshPress) {
			delay = (active == SECTION_PREV || active == SECTION_NEXT ||
			         active == PAGEUP || active == PAGEDOWN ||
			         active == CONFIRM || active == CANCEL) ? 400 : 320;
		}
		nextRepeatTick = SDL_GetTicks() + delay;
		timer = SDL_AddTimer(delay, keyRepeatTick, NULL);
	}

	x = 0;
	while (SDL_PollEvent(&event) && x++ < 30) {
		if (event.type == SDL_KEYUP) {
			uint32_t k = event.key.keysym.sym ? event.key.keysym.sym : event.key.keysym.scancode;
			keystate[k] = false;
		} else if (event.type == SDL_KEYDOWN) {
			uint32_t k = event.key.keysym.sym ? event.key.keysym.sym : event.key.keysym.scancode;
			if (k < SDLK_LAST) lastKeyDownTick[k] = SDL_GetTicks();
			keystate[k] = false;
		}
	}

	return anyactions;
}

bool InputManager::combo() { // eegg
	return !memcmp(input_combo, konami, sizeof(input_combo));
}

void InputManager::dropEvents(bool drop_timer) {
	if (drop_timer && timer) {
		SDL_RemoveTimer(timer); timer = NULL;
	}

	// Never allow virtual hardware events (UDC_CONNECT, MMC_INSERT, etc.) to
	// stay latched in keystate if a pushEventEnd KEYUP was dropped or delayed.
	for (uint32_t x = UDC_CONNECT; x < NUM_ACTIONS; x++) {
		uint32_t k = x - UDC_CONNECT + SDLK_WORLD_0;
		if (k < SDLK_LAST) keystate[k] = false;
	}

	for (uint32_t x = 0; x < actions.size(); x++) {
		actions[x].active = false;
	}
}

void InputManager::pushEvent(size_t action) {
	// Never call SDL_AddTimer from inside hardwareMonitor() (triggers SDL 1.2
	// list_changed timer bug). dropEvents() clears virtual hardware keystate on
	// every update(), so a single KEYDOWN is self-clearing and never latches.
	SDL_Event event;
	event.type = SDL_KEYDOWN;
	event.key.state = SDL_PRESSED;
	event.key.keysym.sym = (SDLKey)(action - UDC_CONNECT + SDLK_WORLD_0);
	SDL_PushEvent(&event);
}

void InputManager::setInterval(int ms, int action) {
	if (action < 0)
		for (uint32_t x = 0; x < actions.size(); x++)
			actions[x].interval = ms;
	else if ((uint32_t)action < actions.size())
		actions[action].interval = ms;
}

uint32_t InputManager::wakeUp(uint32_t interval, void *repeat) {
	// UI redraw wake-up (data1 = NULL): do NOT disturb key-repeat timer or fire held keys
	SDL_Event event;
	event.type = SDL_USEREVENT;
	event.user.code = WAKE_UP;
	event.user.data1 = NULL;
	event.user.data2 = NULL;
	SDL_PushEvent(&event);
	return 0;
}

bool &InputManager::operator[](int action) {
	// if (action<0 || (uint32_t)action>=actions.size()) return false;
	return actions[action].active;
}

bool InputManager::isActive(int action) {
	return actions[action].active;
}

void InputManager::setActive(int action) {
	actions[action].active = true;
}

bool InputManager::scanAction(int action) {
	MappingList mapList = actions[action].maplist;
	for (MappingList::const_iterator it = mapList.begin(); it != mapList.end(); ++it) {
		InputMap map = *it;
		switch (map.type) {
			case MAPPING_TYPE_BUTTON:
				for (int j = 0; j < joysticks.size(); j++) {
					if (SDL_JoystickGetButton(joysticks[j], map.value)) return true;
				}
				break;
			case MAPPING_TYPE_AXIS:
				if (map.num < joysticks.size()) {
					int axyspos = SDL_JoystickGetAxis(joysticks[map.num], map.value);
					if (map.treshold < 0 && axyspos < map.treshold) return true;
					if (map.treshold > 0 && axyspos > map.treshold) return true;
				}
				break;
			case MAPPING_TYPE_KEYPRESS:
				if (keystate[map.value]) return true;
				break;
		}
	}
	return false;
}


// Init hardware virtual events
void InputManager::initHardwareInput() {
	battery = gmenu2x->platform->getBattery();
	battery_pct = gmenu2x->platform->getBatteryPercent();
	devices_ = devices = gmenu2x->platform->getDevices();
	volume_mode_ = volume_mode = gmenu2x->platform->getVolumeMode(gmenu2x->confInt["globalVolume"]);
	mmc_ = mmc = gmenu2x->platform->getMMC();
}

// Monitor hardware and push virtual events when there's any change
uint32_t InputManager::hardwareMonitor() {
	ticks++;
	if (ticks > 30) { // update battery level every 30 ticks
		ticks = 0;
		battery = gmenu2x->platform->getBattery();
		battery_pct = gmenu2x->platform->getBatteryPercent();
	}

	if (ticks > 3) {
		devices = gmenu2x->platform->getDevices();
		if (devices_ != devices) {
			devices_ = devices;
			pushEvent(JOYSTICK_CONNECT);
			return 1000;
		}

		udc = gmenu2x->platform->getUDC();
		if (udc_ != udc) {
			udc_ = udc;
			pushEvent(udc);
			return 1000;
		}

		volume_mode = gmenu2x->platform->getVolumeMode(gmenu2x->confInt["globalVolume"]);
		if (volume_mode_ != volume_mode) {
			volume_mode_ = volume_mode;
			pushEvent(PHONES_CONNECT);
			return 1000;
		}

		tvout = gmenu2x->platform->getTVOutStatus();
		if (tvout_ != tvout) {
			tvout_ = tvout;
			pushEvent(tvout);
			return 1000;
		}

		mmc = gmenu2x->platform->getMMC();
		if (mmc_ != mmc) {
			mmc_ = mmc;
			pushEvent(mmc);
			return 1000;
		}
	}

	return 1000;
}
