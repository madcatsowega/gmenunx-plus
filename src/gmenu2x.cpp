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

#include <iostream>
#include <sstream>
#include <fstream>
#include <algorithm>
#include <stdlib.h>
#include <signal.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <linux/input.h>
#include <linux/soundcard.h>

#include "linkapp.h"
#include "fonthelper.h"
#include "surface.h"
#include "browsedialog.h"
#include "searchdialog.h"
#include "powermanager.h"
#include "gmenu2x.h"
#include "filelister.h"
#include "iconbutton.h"
#include "messagebox.h"
#include "inputdialog.h"
#include "settingsdialog.h"
#include "wallpaperdialog.h"
#include "skindialog.h"
#include "textdialog.h"
#include "terminaldialog.h"
#include "menusettingint.h"
#include "menusettingbool.h"
#include "menusettingrgba.h"
#include "menusettingstring.h"
#include "menusettingmultistring.h"
#include "menusettingfile.h"
#include "menusettingimage.h"
#include "menusettingdir.h"
#include "imageviewerdialog.h"
#include "menusettingdatetime.h"
#include "debug.h"

#include "pkgscannerdialog.h"
#include "libopk.h"

using std::ifstream;
using std::ofstream;
using std::stringstream;
using namespace fastdelegate;

// Use real POSIX sync() directly — never spawn a background `system("sync &")`
// child process while SDL threads or game launch mounts are active.

string prevDateTime = "", newDateTime = "";

#include "menu.h"

GMenu2X *GMenu2X::instance = NULL;

static void quit_all(int err) {
	delete GMenu2X::instance;
	INFO("Quitting GMenuNX...");
	exit(err);
}

static bool key_held_on_boot(void) {
	int fd = open("/dev/input/event0", O_RDONLY | O_NONBLOCK);
	if (fd < 0) return false;
	unsigned char keybits[(KEY_MAX + 7) / 8];
	memset(keybits, 0, sizeof(keybits));
	bool cancel = false;
	if (ioctl(fd, EVIOCGKEY(sizeof(keybits)), keybits) >= 0) {
		/* Hold B (KEY_LEFTALT) or SELECT (KEY_ESC) during boot to cancel auto-resume */
		if ((keybits[KEY_LEFTALT / 8] & (1 << (KEY_LEFTALT % 8))) ||
		    (keybits[KEY_ESC / 8] & (1 << (KEY_ESC % 8)))) {
			cancel = true;
		}
	}
	close(fd);
	return cancel;
}

static void gmenu_resume_log(const char *msg) {
	FILE *f = fopen("/home/retrofw/.resume_debug.log", "a");
	if (!f) return;
	fprintf(f, "[gmenu %lld pid=%d] %s\n", (long long)time(NULL), (int)getpid(), msg);
	fflush(f);
	fsync(fileno(f));
	fclose(f);
}

static void tryAutoResume(void) {
	/* If rs97-qamd is mid-shutdown, park quietly so we never consume .resume_session! */
	if (file_exists("/tmp/rs97_shutting_down")) {
		gmenu_resume_log("shutting_down flag present -> parking");
		while (1) sleep(60);
	}

	/* Commit any cleanly-closed pre-poweroff PlayStats session (or discard stale cross-boot session) */
	{
		PlayStats ps;
		ps.finishPendingSession();
	}

	unlink("/tmp/active_session.env");

	const char *resumePath = "/home/retrofw/.resume_session";
	ifstream f(resumePath);
	if (!f.is_open()) return;
	gmenu_resume_log("found /home/retrofw/.resume_session");

	if (key_held_on_boot()) {
		f.close();
		unlink(resumePath);
		sync();
		gmenu_resume_log("cancelled by key_held_on_boot()");
		INFO("Auto-resume cancelled by user key hold.");
		return;
	}

	string title, execPath, workdir, command, homePath, romFile, romDir, playStatsKey;
	int pkgType = 0, clockMhz = 0, scaleMode = -1;
	string line;
	while (getline(f, line)) {
		if (!line.empty() && line.back() == '\r') line.pop_back();
		string::size_type pos = line.find('=');
		if (pos == string::npos) continue;
		string k = line.substr(0, pos);
		string v = line.substr(pos + 1);
		if (k == "TITLE") title = v;
		else if (k == "EXEC") execPath = v;
		else if (k == "PACKAGE_TYPE") pkgType = atoi(v.c_str());
		else if (k == "WORKDIR") workdir = v;
		else if (k == "COMMAND") command = v;
		else if (k == "CLOCK") clockMhz = atoi(v.c_str());
		else if (k == "SCALEMODE") scaleMode = atoi(v.c_str());
		else if (k == "HOME_PATH") homePath = v;
		else if (k == "ROM_FILE") romFile = v;
		else if (k == "ROM_DIR") romDir = v;
		else if (k == "PLAYSTATS_KEY") playStatsKey = v;
	}
	f.close();

	/* Wait briefly if external SD (/media/...) is still mounting during early boot */
	if (!execPath.empty() && execPath.compare(0, 7, "/media/") == 0 && !file_exists(execPath)) {
		gmenu_resume_log(("waiting for external SD mount: " + execPath).c_str());
		for (int w = 0; w < 30 && !file_exists(execPath); w++) {
			usleep(100000);
		}
	}

	/* One-shot consume before launching so a crashing game can never cause a boot loop */
	unlink(resumePath);
	sync();

	if (command.empty() || execPath.empty() || !file_exists(execPath)) {
		gmenu_resume_log(("skipped: empty or missing exec=" + execPath + " cmd=" + command).c_str());
		WARNING("Auto-resume skipped: missing command or target '%s'", execPath.c_str());
		return;
	}

	if (pkgType == 1) {
		string opk_mount = "umount /mnt >/dev/null 2>&1 || umount -fl /mnt >/dev/null 2>&1; losetup -d /dev/loop1 >/dev/null 2>&1; mount -o loop " +
		                   cmdclean(execPath) + " /mnt";
		int mrc = system(opk_mount.c_str());
		if (mrc != 0) {
			gmenu_resume_log(("mount failed rc=" + std::to_string(mrc) + " exec=" + execPath).c_str());
			ERROR("Auto-resume failed to mount OPK '%s'", execPath.c_str());
			return;
		}
		chdir("/mnt");
	} else if (!workdir.empty()) {
		chdir(workdir.c_str());
	}

	if (scaleMode >= 0) {
		FILE *sf = fopen("/proc/jz/ipu", "w");
		if (sf) { fprintf(sf, "%d\n", scaleMode); fclose(sf); }
	}
	if (clockMhz >= 240 && clockMhz <= 660) {
		FILE *cf = fopen("/proc/jz/clock", "w");
		if (cf) { fprintf(cf, "%d\n", clockMhz); fclose(cf); }
	}

	/*
	 * Cold-boot hardware init normally done by GMenu2X::GMenu2X() + RetroFW():
	 * JZ4760B jz4760_i2s boots with HP_POWER_EN=0 (speaker amp off) and DLV volume=0
	 * until SOUND_MIXER_WRITE_VOLUME is issued on /dev/mixer!
	 */
	{
		system("[ -d /home/retrofw ] && mount -o remount,async /home/retrofw");

		int globalVol = 60;
		int backlightVal = 70;
		ifstream cf(home_path("gmenunx.conf"));
		if (cf.is_open()) {
			string cl;
			while (getline(cf, cl)) {
				if (!cl.empty() && cl.back() == '\r') cl.pop_back();
				string::size_type eq = cl.find('=');
				if (eq == string::npos) continue;
				string ck = cl.substr(0, eq);
				string cv = cl.substr(eq + 1);
				if (ck == "globalVolume") globalVol = atoi(cv.c_str());
				else if (ck == "backlight") backlightVal = atoi(cv.c_str());
			}
			cf.close();
		}
		if (globalVol < 0) globalVol = 0;
		if (globalVol > 100) globalVol = 100;
		if (backlightVal < 1) backlightVal = 1;
		if (backlightVal > 100) backlightVal = 100;

		int mixer_rc = -1;
		int mfd = open("/dev/mixer", O_RDWR);
		if (mfd >= 0) {
			int vol = (globalVol << 8) | globalVol;
			mixer_rc = ioctl(mfd, SOUND_MIXER_WRITE_VOLUME, &vol);
			close(mfd);
		}
		FILE *bf = fopen("/proc/jz/backlight", "w");
		if (bf) { fprintf(bf, "%d\n", backlightVal); fclose(bf); }

		char hwmsg[96];
		snprintf(hwmsg, sizeof(hwmsg), "hw init: globalVolume=%d mixer_rc=%d backlight=%d",
		         globalVol, mixer_rc, backlightVal);
		gmenu_resume_log(hwmsg);
	}

	/* Re-publish active session for rs97-qamd using our PID (preserved across exec!) */
	{
		ofstream af("/tmp/active_session.env");
		if (af.is_open()) {
			af << "PID=" << (int)getpid() << "\n"
			   << "TITLE=" << title << "\n"
			   << "EXEC=" << execPath << "\n"
			   << "PACKAGE_TYPE=" << pkgType << "\n"
			   << "WORKDIR=" << workdir << "\n"
			   << "COMMAND=" << command << "\n"
			   << "CLOCK=" << clockMhz << "\n"
			   << "SCALEMODE=" << scaleMode << "\n"
			   << "HOME_PATH=" << homePath << "\n"
			   << "ROM_FILE=" << romFile << "\n"
			   << "ROM_DIR=" << romDir << "\n";
			if (!playStatsKey.empty()) {
				af << "PLAYSTATS_KEY=" << playStatsKey << "\n";
			}
			af.close();
		}
	}

	/* Start fresh monotonic PlayStats session for the resumed play segment */
	if (!playStatsKey.empty()) {
		PlayStats ps;
		ps.beginSessionByKey(playStatsKey, title, true);
	}

	setenv("RS97_AUTO_RESUME", "1", 1);
	if (!homePath.empty() && dir_exists(homePath)) {
		setenv("HOME", homePath.c_str(), 1);
	}

	gmenu_resume_log(("exec: " + command).c_str());
	INFO("Auto-resuming '%s': %s", title.c_str(), command.c_str());
	string execCmd = "exec " + command;
	execlp("/bin/sh", "/bin/sh", "-c", execCmd.c_str(), NULL);

	/* Fallback if exec failed */
	gmenu_resume_log("execlp failed!");
	unlink("/tmp/active_session.env");
}

int main(int /*argc*/, char * /*argv*/[]) {
	INFO("Starting GMenuNX...");

	signal(SIGINT,  &quit_all);
	signal(SIGSEGV, &quit_all);
	signal(SIGTERM, &quit_all);

	int fd = open("/dev/tty0", O_RDONLY);
	if (fd > 0) {
		ioctl(fd, VT_UNLOCKSWITCH, 1);
		ioctl(fd, KDSETMODE, KD_TEXT);
		ioctl(fd, KDSKBMODE, K_XLATE);
		close(fd);
	}

	tryAutoResume();

	usleep(1000);

	new GMenu2X();

	return 0;
}

GMenu2X::~GMenu2X() {
	if (menu != NULL) {
		writeConfig();
	}
}

void GMenu2X::stopTimers() {
	if (powerManager != NULL) {
		powerManager->stopDaemon();
	}
	if (input != NULL) {
		input->stopTimers();
	}
	if (SDL_WasInit(SDL_INIT_TIMER)) {
		SDL_QuitSubSystem(SDL_INIT_TIMER);
	}
}

void GMenu2X::quit(bool all, int targetCpu) {
	// Stop all timers and join SDL's timer thread BEFORE flushing/deleting objects
	// so no background callback can race with teardown or fork()/exec().
	stopTimers();

	if (s != NULL) {
		s->flip(); // single flush
	}

	if (menu != NULL) {
		writeConfig();
	}

	delete input; input = NULL;
	delete menu; menu = NULL;
	delete s; s = NULL;
	delete font; font = NULL;
	delete titlefont; titlefont = NULL;
	delete powerManager; powerManager = NULL;

	SDL_Quit();

	fflush(NULL);
	sync();

	// Apply game CPU clock last, after all SDL threads and SD/MMC I/O are idle.
	if (targetCpu > 0 && platform != NULL && targetCpu != (int)platform->cpu_menu) {
		platform->setCPU(targetCpu);
	}

	delete platform; platform = NULL;

	if (all) {
		quit_all(0);
	}
}

GMenu2X::GMenu2X() {
	GMenu2X::instance = this;

	platform = PlatformInit(this);

	mkdir(home_path().c_str(), 0777);

	readConfig(home_path("gmenunx.conf"), true);

	playStats.finishPendingSession();

	platform->setScaleMode(0);
	platform->cpu_menu = confInt["cpuMenu"];
	platform->setCPU(platform->cpu_menu);

	setBacklight(confInt["backlight"]);
	setVolume(confInt["globalVolume"]);

	setenv("SDL_FBCON_DONT_CLEAR", "1", 0);
	setenv("SDL_NOMOUSE", "1", 1);

	if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_TIMER | SDL_INIT_JOYSTICK) < 0) {
		ERROR("Could not initialize SDL: %s", SDL_GetError());
		quit();
		return;
	}
	SDL_WM_SetCaption("gmenunx", NULL);
	SDL_ShowCursor(SDL_DISABLE);

	input = new InputManager(this, home_path("input.conf"));

	setInputSpeed();

	s = new Surface(platform->w, platform->h, platform->bpp);

	setSkin(confStr["skin"], true);

	currBackdrop = confStr["wallpaper"];
	confStr["wallpaper"] = setBackground(s, currBackdrop);

	bg = new Surface(s);

	powerManager = new PowerManager(this, confInt["backlightTimeout"], confInt["powerTimeout"]);

	menu = new Menu(this);
	initMenu();

	if (readTmp() && confInt["outputLogs"]) {
		viewLog();
	};

	input->dropEvents();

	powerManager->resetSuspendTimer();

	// recover last session
	if (confInt["selectorElement"] >= 0 && menu->getLinkApp() != NULL && (!menu->getLinkApp()->getSelectorDir().empty() || !confStr["selectorDir"].empty())) {
		if (confInt["skinBackdrops"] & BD_DIALOG)
			setBackground(bg, currBackdrop);
		else
			setBackground(bg, confStr["wallpaper"]);
		menu->getLinkApp()->selector(confInt["selectorElement"], confStr["selectorDir"]);
	}

	menu->exec();
}

bool GMenu2X::inputCommonActions(bool &inputAction) {
	bool anyRealInput = false;
	for (int a = 0; a < NUM_ACTIONS; a++) {
		if (a != WAKE_UP && input->isActive(a)) {
			anyRealInput = true;
			break;
		}
	}

	if (powerManager->poweroffPending && !anyRealInput) {
		setVolume(0);
		quit(false);
		sync();
		execlp("/sbin/poweroff", "/sbin/poweroff", NULL);
		return true;
	}

	if (powerManager->suspendPending && !anyRealInput) {
		powerManager->doSuspend(1);
		s->box(0, 0, platform->w, platform->h, 0, 0, 0, 255);
		s->flip();
		while (true) {
			if (input->update()) {
				if (powerManager->poweroffPending) {
					setVolume(0);
					quit(false);
					sync();
					execlp("/sbin/poweroff", "/sbin/poweroff", NULL);
					return true;
				}
				bool woke = false;
				bool hwEvent = false;
				for (int a = 0; a < NUM_ACTIONS; a++) {
					if (a != WAKE_UP && input->isActive(a)) {
						woke = true;
						if (a >= UDC_CONNECT) hwEvent = true;
						break;
					}
				}
				if (woke) {
					powerManager->doSuspend(0);
					if (!hwEvent) {
						input->dropEvents();
						input->setActive(WAKE_UP);
						return true;
					}
					break;
				}
			}
		}
	}

	if (powerManager->suspendActive) {
		if (anyRealInput) {
			powerManager->doSuspend(0);
			input->dropEvents();
			input->setActive(WAKE_UP);
		} else {
			s->box(0, 0, platform->w, platform->h, 0, 0, 0, 255);
			s->flip();
		}
		return true;
	}

	if (anyRealInput) powerManager->resetSuspendTimer();

	uint32_t button_hold = SDL_GetTicks();

	int wasActive = 0;

	while (input->isActive(POWER)) { // POWER HOLD
		wasActive = POWER;

		input->update();

		if (SDL_GetTicks() - button_hold > 1000) {
			wasActive = 0;
			powerManager->doSuspend(1);
			s->box(0, 0, platform->w, platform->h, 0, 0, 0, 255);
			s->flip();
			while (input->isActive(POWER)) {
				input->update();
			}
			// Sleep in SDL_WaitEvent (0% CPU) until any real button/hardware event wakes us
			while (true) {
				if (input->update()) {
					if (powerManager->poweroffPending) {
						setVolume(0);
						quit(false);
						sync();
						execlp("/sbin/poweroff", "/sbin/poweroff", NULL);
						return true;
					}
					bool woke = false;
					for (int a = 0; a < NUM_ACTIONS; a++) {
						if (a != WAKE_UP && input->isActive(a)) { woke = true; break; }
					}
					if (woke) break;
				}
			}
			powerManager->doSuspend(0);
			input->dropEvents();
			input->setActive(WAKE_UP);
			return true;
		}
	}

	while (input->isActive(SETTINGS)) { // SETTINGS HOLD
		wasActive = SETTINGS;

		input->update();

		if (SDL_GetTicks() - button_hold > 1000) {
			wasActive = SCREENSHOT;
			break;
		}
	}

	while (input->isActive(MENU)) { // MENU HOLD
		wasActive = MENU;

		input->update();

		if (input->isActive(SETTINGS)) {
			wasActive = POWER;
		} else if (input->isActive(BACKLIGHT_HOTKEY)) {
			wasActive = BACKLIGHT;
		} else if (input->isActive(VOLUME_HOTKEY)) {
			wasActive = VOLUP;
		} else if (input->isActive(POWER)) {
			wasActive = UDC_CONNECT;
		} else if (input->isActive(CONFIRM) || input->isActive(CANCEL)) {
			wasActive = 0;
			break;
		} else {
			continue;
		}
		break;
	}

	input->setActive(wasActive);

	if (input->isActive(POWER)) {
		// powerManager->doSuspend(1);
		poweroffDialog();

	} else if (input->isActive(SCREENSHOT)) {
		if (!saveScreenshot(confStr["homePath"])) {
			ERROR("Can't save screenshot");
			return true;
		}
		MessageBox mb(this, tr["Screenshot saved"]);
		mb.setAutoHide(1000);
		mb.exec();

	} else if (input->isActive(VOLUP) || input->isActive(VOLDOWN)) {
		setVolume(confInt["globalVolume"], true);

	} else if (input->isActive(BACKLIGHT) && !file_exists("/tmp/rs97_toast.sock")) {
		setBacklight(confInt["backlight"], true);

	} else if (input->isActive(UDC_CONNECT)) {
		powerManager->setPowerTimeout(0);
		input->battery = 6;
		input->battery_pct = -1;
		platform->setUDC(UDC_CONNECT);

	} else if (input->isActive(UDC_REMOVE)) {
		platform->setUDC(UDC_REMOVE);
		inetIcon = "";
		input->battery = platform->getBattery();
		input->battery_pct = platform->getBatteryPercent();
		powerManager->setPowerTimeout(confInt["powerTimeout"]);

	} else if (input->isActive(TV_CONNECT)) {
		platform->setTVOut(-1);

	} else if (input->isActive(TV_REMOVE)) {
		platform->setTVOut(TV_OFF);

	} else if (input->isActive(JOYSTICK_CONNECT)) {
		input->initJoysticks(true);

	// } else if (input->isActive(PHONES_CONNECT)) {
	// 	// tvOutDialog(TV_OFF);
	// 	WARNING("volume mode changed");
	// 	return true;

	} else if (input->isActive(MMC_INSERT) || input->isActive(MMC_REMOVE)) {
		confInt["section"] = menu->getSectionIndex();
		confInt["link"] = menu->getLinkIndex();
		initMenu();

	} else {
		return false;
	}
	return true;
}

void GMenu2X::cls(Surface *s, bool flip) {
	if (s == NULL) {
		s = this->s;
	}

	s->box((SDL_Rect){0, 0, s->width(), s->height()}, (RGBAColor){0, 0, 0, 255});

	if (flip) {
		s->flip();
	}
}

string GMenu2X::setBackground(Surface *bg, string wallpaper) {
	if (!sc.exists(wallpaper)) { // search and scale background
		if (wallpaper.empty() || sc[wallpaper] == NULL) {
			DEBUG("Searching wallpaper");
			FileLister fl;
			fl.showDirectories = false;
			fl.showFiles = true;
			fl.setFilter(".png,.jpg,.jpeg,.bmp");
			fl.browse(data_path("skins/Default/wallpapers"));
			wallpaper = data_path("skins/Default/wallpapers/") + fl.getFiles()[0];
		}
		if (sc[wallpaper] == NULL) return "";
		if (sc[wallpaper]->width() != platform->w || sc[wallpaper]->height() != platform->h) {
			if (confStr["bgscale"] == "Stretch") sc[wallpaper]->softStretch(platform->w, platform->h, SScaleStretch);
			else if (confStr["bgscale"] == "Crop") sc[wallpaper]->softStretch(platform->w, platform->h, SScaleMax);
			else if (confStr["bgscale"] == "Aspect") sc[wallpaper]->softStretch(platform->w, platform->h, SScaleFit);
		}
	}

	cls(bg, false);
	sc[wallpaper]->blit(bg, (platform->w - sc[wallpaper]->width()) / 2, (platform->h - sc[wallpaper]->height()) / 2);
	return wallpaper;
}

void GMenu2X::initFont() {
	string skinFont = confStr["skinFont"] == "Default" ? data_path("skins/Default/font.ttf") : sc.getSkinFilePath("font.ttf");

	if (font && font->font && font->getFontName() == skinFont && font->getFontSize() == skinConfInt["fontSize"]) {
		font->setColor(skinConfColor["font"]);
		font->setOutlineColor(skinConfColor["fontOutline"]);
	} else {
		delete font;
		font = new FontHelper(skinFont, skinConfInt["fontSize"], skinConfColor["font"], skinConfColor["fontOutline"]);
		if (!font->font) {
			delete font;
			font = new FontHelper(data_path("skins/Default/font.ttf"), skinConfInt["fontSize"], skinConfColor["font"], skinConfColor["fontOutline"]);
		}
	}

	if (titlefont && titlefont->font && titlefont->getFontName() == skinFont && titlefont->getFontSize() == skinConfInt["fontSizeTitle"]) {
		titlefont->setColor(skinConfColor["font"]);
		titlefont->setOutlineColor(skinConfColor["fontOutline"]);
	} else {
		delete titlefont;
		titlefont = new FontHelper(skinFont, skinConfInt["fontSizeTitle"], skinConfColor["font"], skinConfColor["fontOutline"]);
		if (!titlefont->font) {
			delete titlefont;
			titlefont = new FontHelper(data_path("skins/Default/font.ttf"), skinConfInt["fontSizeTitle"], skinConfColor["font"], skinConfColor["fontOutline"]);
		}
	}
}

void GMenu2X::initMenu() {
	// Menu structure handler
	menu->initLayout();
	menu->readSections();
	menu->readLinks();

	for (uint32_t i = 0; i < menu->getSections().size(); i++) {
		// Add virtual links in the applications section
		if (menu->getSections()[i] == "applications") {
			menu->addActionLink(i, "Explorer", MakeDelegate(this, &GMenu2X::explorer), "Browse files and launch apps", "explorer.png");
			if (platform->ext_sd) {
				menu->addActionLink(i, "Umount", MakeDelegate(this, &GMenu2X::umountSdDialog), "Umount external media device", "eject.png");
			}
		}
		// Add virtual links in the setting section
		else if (menu->getSections()[i] == "settings") {
			menu->addActionLink(i, "Settings", MakeDelegate(this, &GMenu2X::settings), "Configure system", "configure.png");
			menu->addActionLink(i, "Skin", MakeDelegate(this, &GMenu2X::skinMenu), "Appearance & skin settings", "skin.png");
			if (file_exists(home_path("log.txt"))) {
				menu->addActionLink(i, "Log Viewer", MakeDelegate(this, &GMenu2X::viewLog), "Displays last launched program's output", "ebook.png");
			}

			menu->addActionLink(i, "Playtime", MakeDelegate(this, &GMenu2X::showPlaytime), "View game playtime statistics", "ebook.png");
			menu->addActionLink(i, "About", MakeDelegate(this, &GMenu2X::about), "Info about GMenuNX", "about.png");
			menu->addActionLink(i, "Power", MakeDelegate(this, &GMenu2X::poweroffDialog), "Power menu", "exit.png");
		}
	}
	int targetSec = confInt["section"];
	if (!confStr["sectionName"].empty()) {
		int byName = menu->getSectionIndexByName(confStr["sectionName"]);
		if (byName >= 0) targetSec = byName;
	}
	menu->setSectionIndex(targetSec);

	int targetLink = confInt["link"];
	if (!confStr["linkTitle"].empty() && menu->sectionLinks() != NULL) {
		linklist *ll = menu->sectionLinks();
		for (size_t i = 0; i < ll->size(); i++) {
			if (ll->at(i)->getTitle() == confStr["linkTitle"]) {
				targetLink = (int)i;
				break;
			}
		}
	}
	menu->setLinkIndex(targetLink);
	confInt["lastSection"] = menu->getSectionIndex();
	confInt["lastLink"] = menu->getLinkIndex();
}

void GMenu2X::settings() {
	powerManager->clearTimer();

	string lang = tr.getLang();

	vector<string> opFactory;
	opFactory.push_back(">>");
	string tmp = ">>";

	SettingsDialog sd(this, /*ts,*/ tr["Settings"], "skin:icons/configure.png");
	sd.allowCancel = false;

	int prevgamma = confInt["gamma"];

	sd.addSetting(new MenuSettingMultiString(this, tr["Language"], tr["Set the language used by GMenuNX"], &lang, tr.getLanguages()));

	if (platform->rtc) {
		prevDateTime = get_date_time();
		newDateTime = prevDateTime;
		sd.addSetting(new MenuSettingDateTime(this, tr["Date & Time"], tr["Set system's date & time"], &newDateTime));
	}

	sd.addSetting(new MenuSettingDir(this, tr["Home path"],	tr["Set as home for launched links"], &confStr["homePath"]));

	if (platform->udc) {
		vector<string> usbMode;
		usbMode.push_back("Ask");
		usbMode.push_back("Storage");
		usbMode.push_back("Charger");
		sd.addSetting(new MenuSettingMultiString(this, tr["USB mode"], tr["Define default USB mode"], &confStr["usbMode"], usbMode));
	}

	if (platform->tvout) {
		vector<string> tvMode;
		tvMode.push_back("Ask");
		tvMode.push_back("NTSC");
		tvMode.push_back("PAL");
		tvMode.push_back("OFF");
		sd.addSetting(new MenuSettingMultiString(this, tr["TV mode"], tr["Define default TV mode"], &confStr["tvMode"], tvMode));
	}

	sd.addSetting((MenuSettingInt *)(new MenuSettingInt(this, tr["Suspend timeout"], tr["Seconds until suspend the device when inactive"], &confInt["backlightTimeout"], 30, 0, 300))->setOff(9));
	sd.addSetting((MenuSettingInt *)(new MenuSettingInt(this, tr["Power timeout"], tr["Minutes to poweroff system if inactive"], &confInt["powerTimeout"], 10, 0, 300))->setOff(0));
	sd.addSetting(new MenuSettingInt(this, tr["Menu clock"], tr["Set menu CPU speed in MHz (lower saves battery)"], &confInt["cpuMenu"], 420, 240, 600, 30));
	sd.addSetting(new MenuSettingInt(this, tr["Backlight"], tr["Set LCD backlight"], &confInt["backlight"], 70, 1, 100, 1, MakeDelegate(this, &GMenu2X::updateBacklightSetting)));
	sd.addSetting(new MenuSettingInt(this, tr["Audio volume"], tr["Set the default audio volume"], &confInt["globalVolume"], 60, 0, 100));

	vector<string> lastSelectionMode;
	lastSelectionMode.push_back("File");
	lastSelectionMode.push_back("Application");
	lastSelectionMode.push_back("OFF");
	sd.addSetting(new MenuSettingMultiString(this, tr["Remember selection"], tr["Remember the last selected section, link and file"], &confStr["saveSelection"], lastSelectionMode));

	int prevShowRecents = confInt["showRecents"];
	int prevCleanRom = confInt["cleanRomNames"];
	string prevFavSort = confStr["favSort"];

	vector<string> perfHudModes;
	perfHudModes.push_back("OFF");
	perfHudModes.push_back("Top-Left");
	perfHudModes.push_back("Top-Right");
	perfHudModes.push_back("Bottom-Left");
	perfHudModes.push_back("Bottom-Right");
	sd.addSetting(new MenuSettingMultiString(this, tr["Performance HUD"], tr["Show in-game FPS, CPU usage and MHz overlay"], &confStr["perfHud"], perfHudModes));

	vector<string> favSortModes;
	favSortModes.push_back("A-Z");
	favSortModes.push_back("Most Played");
	favSortModes.push_back("Recently Played");
	favSortModes.push_back("Custom");
	sd.addSetting(new MenuSettingMultiString(this, tr["Favourites sort"], tr["How links in Favourites tab are ordered"], &confStr["favSort"], favSortModes));

	sd.addSetting(new MenuSettingBool(this, tr["Battery percentage"], tr["Show battery percentage next to battery icon"], &confInt["batteryPercent"]));
	sd.addSetting(new MenuSettingBool(this, tr["Low battery alerts"], tr["Show warning toast at 15% and 5% battery"], &confInt["lowBattAlert"]));
	sd.addSetting(new MenuSettingBool(this, tr["Recents tab"], tr["Show recently played games section"], &confInt["showRecents"]));
	sd.addSetting(new MenuSettingBool(this, tr["Clean ROM names"], tr["Sort and display ROMs without leading number prefixes"], &confInt["cleanRomNames"]));

	sd.addSetting(new MenuSettingBool(this, tr["Output logs"], tr["Logs the link's output to read with Log Viewer"], &confInt["outputLogs"]));
	sd.addSetting(new MenuSettingMultiString(this, tr["Reset settings"], tr["Choose settings to reset back to defaults"], &tmp, opFactory, 0, MakeDelegate(this, &GMenu2X::resetSettings)));

	if (sd.exec() && sd.edited() && sd.save) {
		if (confStr["lang"] != lang) {
			confStr["lang"] = lang;
			tr.setLang(lang);
		}

		if (!confStr["perfHud"].empty() && confStr["perfHud"] != "OFF") {
			confStr["perfHudLast"] = confStr["perfHud"];
		}
		setBacklight(confInt["backlight"], false);
		platform->cpu_menu = confInt["cpuMenu"];
		platform->setCPU(platform->cpu_menu);
		writeConfig();

		if (prevShowRecents != confInt["showRecents"]) {
			initMenu();
		} else if (prevFavSort != confStr["favSort"] || prevCleanRom != confInt["cleanRomNames"]) {
			menu->sortFavourites();
		}

		if (prevgamma != confInt["gamma"]) {
			platform->setGamma(confInt["gamma"]);
		}

		if (prevDateTime != newDateTime) {
			set_date_time(newDateTime.c_str());
			quit();
		}
	}
	powerManager->setSuspendTimeout(confInt["backlightTimeout"]);
	powerManager->setPowerTimeout(confInt["powerTimeout"]);
}

void GMenu2X::resetSettings() {
	bool
		reset_gmenu = false,
		reset_skin = false,
		reset_icon = false,
		/* reset_homedir = false, */
		reset_manual = false,
		reset_parameter = false,
		reset_backdrop = false,
		reset_filter = false,
		reset_directory = false,
		reset_boxart = false,
		reset_cpu = false;

	SettingsDialog sd(this, /*ts,*/ tr["Reset settings"], "skin:icons/configure.png");
	sd.addSetting(new MenuSettingBool(this, tr["GMenuNX"], tr["Reset GMenuNX settings"], &reset_gmenu));
	sd.addSetting(new MenuSettingBool(this, tr["Default skin"], tr["Reset Default skin settings back to default"], &reset_skin));
	sd.addSetting(new MenuSettingBool(this, tr["Icons"], tr["Reset link's icon back to default"], &reset_icon));
	sd.addSetting(new MenuSettingBool(this, tr["Manuals"], tr["Unset link's manual"], &reset_manual));
	// sd.addSetting(new MenuSettingBool(this, tr["Home directory"], tr["Unset link's home directory"], &reset_homedir));
	sd.addSetting(new MenuSettingBool(this, tr["Parameters"], tr["Unset link's additional parameters"], &reset_parameter));
	sd.addSetting(new MenuSettingBool(this, tr["Backdrops"], tr["Unset link's backdrops"], &reset_backdrop));
	sd.addSetting(new MenuSettingBool(this, tr["Filters"], tr["Unset link's selector file filters"], &reset_filter));
	sd.addSetting(new MenuSettingBool(this, tr["Directories"], tr["Unset link's selector directory"], &reset_directory));
	sd.addSetting(new MenuSettingBool(this, tr["Box art"], tr["Unset link's selector box art path"], &reset_boxart));

	if (platform->cpu_max != platform->cpu_min) {
		sd.addSetting(new MenuSettingBool(this, tr["CPU speed"], tr["Reset link's custom CPU speed back to default"], &reset_cpu));
	}

	if (sd.exec() && sd.edited() && sd.save) {
		MessageBox mb(this, tr["Changes will be applied to ALL\napps and GMenuNX. Are you sure?"], "skin:icons/exit.png");
		mb.setButton(CANCEL, tr["Cancel"]);
		mb.setButton(MANUAL,  tr["Yes"]);
		if (mb.exec() != MANUAL) return;

		for (uint32_t s = 0; s < menu->getSections().size(); s++) {
			for (uint32_t l = 0; l < menu->sectionLinks(s)->size(); l++) {
				menu->setSectionIndex(s);
				menu->setLinkIndex(l);
				if (menu->getLinkApp() == NULL) continue;
				if (reset_cpu)			menu->getLinkApp()->setCPU();
				if (reset_icon)			menu->getLinkApp()->setIcon("");
				if (reset_manual)		menu->getLinkApp()->setManual("");
				if (reset_parameter) 	menu->getLinkApp()->setParams("");
				if (reset_filter) 		menu->getLinkApp()->setSelectorFilter("");
				if (reset_directory) 	menu->getLinkApp()->setSelectorDir("");
				if (reset_boxart) 		menu->getLinkApp()->setSelectorScreens("");
				if (reset_backdrop) 	menu->getLinkApp()->setBackdrop("");
				menu->getLinkApp()->save();
			}
		}
		if (reset_skin) {
			unlink(home_path("skins/Default/skin.conf").c_str());
		}
		if (reset_gmenu) {
			unlink(home_path("gmenunx.conf").c_str());
			readConfig(home_path("gmenunx.conf"), true);
		}
		quit();
	}
}

bool GMenu2X::readTmp() {
	ifstream f("/tmp/gmenunx.tmp", std::ios_base::in);
	if (!f.is_open()) return false;

	string line;

	while (getline(f, line, '\n')) {
		string::size_type pos = line.find("=");
		string name = trim(line.substr(0, pos));
		string value = trim(line.substr(pos + 1));

		if (name == "section") { menu->setSectionIndex(atoi(value.c_str())); confInt["lastSection"] = menu->getSectionIndex(); }
		else if (name == "link") { menu->setLinkIndex(atoi(value.c_str())); confInt["lastLink"] = menu->getLinkIndex(); }
		else if (name == "selectorElement") confInt["selectorElement"] = atoi(value.c_str());
		else if (name == "selectorDir") confStr["selectorDir"] = value;
		// else if (name == "TVOut") TVOut = atoi(value.c_str());
		else if (name == "tvout") input->tvout_ = atoi(value.c_str());
		else if (name == "udc") input->udc_ = atoi(value.c_str());
		else if (name == "currBackdrop") currBackdrop = value;
		else if (name == "explorerLastDir") confStr["explorerLastDir"] = value;
	}
	// if (TVOut > 2) TVOut = 0;
	f.close();
	unlink("/tmp/gmenunx.tmp");
	return true;
}

void GMenu2X::writeTmp() {
	ofstream f("/tmp/gmenunx.tmp");
	if (!f.is_open()) return;

	f << "section=" << menu->getSectionIndex() << std::endl;
	f << "link=" << menu->getLinkIndex() << std::endl;
	f << "selectorElement=" << confInt["selectorElement"] << std::endl;
	f << "selectorDir=" << confStr["selectorDir"] << std::endl;
	f << "udc=" << input->udc << std::endl;
	f << "tvout=" << input->tvout << std::endl;
	// f << "TVOut=" << TVOut << std::endl;
	f << "currBackdrop=" << currBackdrop << std::endl;
	if (!confStr["explorerLastDir"].empty()) f << "explorerLastDir=" << confStr["explorerLastDir"] << std::endl;
	f.close();
}

void GMenu2X::readConfig(string conffile, bool defaults) {
	if (defaults) {
		// Defaults *** Sync with default values in writeConfig
		confStr["saveSelection"] = "File";
		confInt["section"] = 0;
		confInt["link"] = 0;
		confInt["lastSection"] = -1;
		confInt["lastLink"] = -1;
		confInt["selectorElement"] = -1;
		confInt["skinBackdrops"] = 0;
		confStr["homePath"] = home_path("../");
		confInt["globalVolume"] = 60;
		confStr["bgscale"] = "Crop";
		confStr["skinFont"] = "Skin";
		confInt["backlightTimeout"] = 30;
		confInt["powerTimeout"] = 10;
		confInt["cpuMenu"] = 420;
		confInt["backlight"] = 70;
		confInt["batteryPercent"] = 1;
		confInt["lowBattAlert"] = 1;
		confInt["showRecents"] = 1;
		confInt["cleanRomNames"] = 1;
		confStr["perfHud"] = "OFF";
		confStr["favSort"] = "A-Z";
	}

	ifstream f(conffile, std::ios_base::in);
	if (f.is_open()) {
		string line;
		while (getline(f, line, '\n')) {
			string::size_type pos = line.find("=");
			string name = trim(line.substr(0, pos));
			string value = trim(line.substr(pos + 1));

			if (value.length() > 1 && value.at(0) == '"' && value.at(value.length() - 1) == '"')
				confStr[name] = value.substr(1, value.length() - 2);
			else
				confInt[name] = atoi(value.c_str());
		}
		f.close();
	}
	
	if (confStr["saveSelection"] != "File") {
		confInt["selectorElement"] = -1;
		confStr["selectorDir"] = "";
	}

	tr.setLang(confStr["lang"]);
	if (!confStr["wallpaper"].empty() && !file_exists(confStr["wallpaper"])) confStr["wallpaper"] = "";
	if (confStr["skin"].empty() || !dir_exists(confStr["skin"])) {
		if (dir_exists(data_path("skins/MidnightMinimal")))
			confStr["skin"] = data_path("skins/MidnightMinimal");
		else
			confStr["skin"] = data_path("skins/Default");
	}

	evalIntConf(&confInt["backlightTimeout"], 30, 0, 300);
	evalIntConf(&confInt["powerTimeout"], 10, 0, 300);
	evalIntConf(&confInt["outputLogs"], 0, 0, 1 );
	evalIntConf(&confInt["cpuMenu"], 420, 240, 600);
	evalIntConf(&confInt["globalVolume"], 60, 0, 100 );
	evalIntConf(&confInt["backlight"], 70, 1, 100);
	evalIntConf(&confInt["batteryPercent"], 1, 0, 1);
	evalIntConf(&confInt["lowBattAlert"], 1, 0, 1);
	evalIntConf(&confInt["showRecents"], 1, 0, 1);
	evalIntConf(&confInt["cleanRomNames"], 1, 0, 1);
	if (confStr["perfHud"].empty()) confStr["perfHud"] = "OFF";
	if (confStr["favSort"].empty()) confStr["favSort"] = "A-Z";
	evalIntConf(&confInt["minBattery"], 3550, 1, 10000);
	evalIntConf(&confInt["maxBattery"], 3720, 1, 10000);
}

void GMenu2X::writeConfig() {
	if (confStr["saveSelection"] != "OFF" && menu != NULL) {
		if (confStr["saveSelection"] == "File") {
			confInt["section"] = (confInt["lastSection"] >= 0) ? confInt["lastSection"] : menu->getSectionIndex();
			confInt["link"] = (confInt["lastLink"] >= 0) ? confInt["lastLink"] : menu->getLinkIndex();
		} else {
			confInt["section"] = menu->getSectionIndex();
			confInt["link"] = menu->getLinkIndex();
			confInt["selectorElement"] = -1;
			confStr["selectorDir"] = "";
		}
		if (confInt["section"] >= 0 && confInt["section"] < (int)menu->getSections().size()) {
			confStr["sectionName"] = menu->getSections()[confInt["section"]];
			linklist *ll = menu->sectionLinks(confInt["section"]);
			if (ll != NULL && confInt["link"] >= 0 && confInt["link"] < (int)ll->size()) {
				confStr["linkTitle"] = ll->at(confInt["link"])->getTitle();
			} else {
				confStr["linkTitle"] = "";
			}
		}
	} else {
		confInt["selectorElement"] = -1;
		confStr["selectorDir"] = "";
		confStr["sectionName"] = "";
		confStr["linkTitle"] = "";
	}

	ofstream f(home_path("gmenunx.conf"));
	if (!f.is_open()) return;

	for (ConfStrHash::iterator curr = confStr.begin(); curr != confStr.end(); curr++) {
		if (
			// deprecated
			curr->first == "sectionBarPosition" ||
			curr->first == "tvoutEncoding" ||
			curr->first == "datetime" ||
			curr->first == "explorerLastDir" ||
			curr->first == "defaultDir" ||

			// defaults
			(curr->first == "homePath" && curr->second == home_path("../")) ||
			(curr->first == "skin" && curr->second == "Default") ||
			(curr->first == "previewMode" && curr->second == "Miniature") ||
			(curr->first == "skinFont" && curr->second == "Skin") ||
			(curr->first == "usbMode" && curr->second == "Ask") ||
			(curr->first == "tvMode" && curr->second == "Ask") ||
			(curr->first == "lang" && curr->second.empty()) ||
			(curr->first == "lang" && curr->second == "English") ||
			(curr->first == "bgscale" && curr->second.empty()) ||
			(curr->first == "bgscale" && curr->second == "Crop") ||
			(curr->first == "saveSelection" && curr->second == "File") ||

			curr->first.empty() || curr->second.empty()
		) continue;

		f << curr->first << "=\"" << curr->second << "\"" << std::endl;
	}

	for (ConfIntHash::iterator curr = confInt.begin(); curr != confInt.end(); curr++) {
		if (
			// deprecated
			curr->first == "batteryLog" ||
			curr->first == "maxClock" ||
			curr->first == "minClock" ||
			curr->first == "menuClock" ||
			curr->first == "TVOut" ||
			curr->first == "cpuLink" ||
			curr->first == "cpuMax" ||
			curr->first == "cpuMin" ||

			// moved to skin conf
			curr->first == "linkCols" ||
			curr->first == "linkRows" ||
			curr->first == "sectionBar" ||
			curr->first == "sectionLabel" ||
			curr->first == "linkLabel" ||
			
			//Temporals
			curr->first == "lastSection" ||
			curr->first == "lastLink" ||
			
			// defaults
			(curr->first == "skinBackdrops" && curr->second == 0) ||
			(curr->first == "backlightTimeout" && curr->second == 30) ||
			(curr->first == "powerTimeout" && curr->second == 10) ||
			(curr->first == "outputLogs" && curr->second == 0) ||
			(curr->first == "cpuMenu" && curr->second == 420) ||
			(curr->first == "globalVolume" && curr->second == 60) ||
			(curr->first == "backlight" && curr->second == 70) ||
			(curr->first == "minBattery" && curr->second == 3550) ||
			(curr->first == "maxBattery" && curr->second == 3720) ||
			(curr->first == "section" && ( curr->second == 0 || confStr["saveSelection"] == "OFF" )) ||
			(curr->first == "link" && ( curr->second == 0 || confStr["saveSelection"] == "OFF" )) ||
			(curr->first == "selectorElement" && curr->second == -1) ||

			curr->first.empty()
		) continue;

		f << curr->first << "=" << curr->second << std::endl;
	}
	f.close();
	sync();
}

void GMenu2X::writeSkinConfig() {
	if (confStr["skin"] == data_path("skins/Default")) {
		mkdir(home_path("skins").c_str(), 0777);
		mkdir(home_path("skins/Default").c_str(), 0777);
		confStr["skin"] = home_path("skins/Default");
	}

	ofstream f(confStr["skin"] + "/skin.conf");
	if (!f.is_open()) return;

	for (ConfStrHash::iterator curr = skinConfStr.begin(); curr != skinConfStr.end(); curr++) {
		if (curr->first.empty() || curr->second.empty()) {
			continue;
		}

		f << curr->first << "=\"" << curr->second << "\"" << std::endl;
	}

	for (ConfIntHash::iterator curr = skinConfInt.begin(); curr != skinConfInt.end(); curr++) {
		if (
			curr->first == "titleFontSize" ||
			curr->first == "sectionBarHeight" ||
			curr->first == "linkHeight" ||
			curr->first == "selectorPreviewX" ||
			curr->first == "selectorPreviewY" ||
			curr->first == "selectorPreviewWidth" ||
			curr->first == "selectorPreviewHeight" ||
			curr->first == "selectorX" ||
			curr->first == "linkItemHeight" ||
			curr->first == "topBarHeight" ||

			(curr->first == "previewWidth" && curr->second == 128) ||
			(curr->first == "linkCols" && curr->second == 4) ||
			(curr->first == "linkRows" && curr->second == 4) ||
			(curr->first == "sectionBar" && curr->second == SB_CLASSIC) ||
			(curr->first == "sectionLabel" && curr->second == 1) ||
			(curr->first == "linkLabel" && curr->second == 1) ||
			(curr->first == "showDialogIcon" && curr->second == 1) ||

			curr->first.empty()
		) {
			continue;
		}

		f << curr->first << "=" << curr->second << std::endl;
	}

	vector<std::string> valid {
		"topBarBg",
		"listBg",
		"bottomBarBg",
		"selectionBg",
		"previewBg",
		"messageBoxBg",
		"messageBoxBorder",
		"messageBoxSelection",
		"font",
		"fontOutline",
		"fontAlt",
		"fontAltOutline"
	};

	for (ConfColorHash::iterator curr = skinConfColor.begin(); curr != skinConfColor.end(); curr++) {
		if (count(valid.begin(), valid.end(), curr->first)) {
			f << curr->first << "=" << rgbatostr(curr->second) << std::endl;
		}
	}

	f.close();

	sync();
}

void GMenu2X::setSkin(string skin, bool clearSC) {
	input->update(false);
	if (input->isActive(SETTINGS)) skin = data_path("skins/Default");

	confStr["skin"] = skin;

	// Clear previous skin settings
	skinConfStr.clear();
	skinConfInt.clear();

	// Defaults *** Sync with default values in writeConfig
	skinConfInt["sectionBar"] = SB_CLASSIC;
	skinConfInt["sectionLabel"] = 1;
	skinConfInt["linkLabel"] = 1;
	skinConfInt["showDialogIcon"] = 1;

	// clear collection and change the skin path
	if (clearSC) {
		sc.clear();
	}

	sc.setSkin(skin);

	// reset colors to the default values
	skinConfColor["topBarBg"] = (RGBAColor){44, 129, 213, 255};
	skinConfColor["listBg"] = (RGBAColor){0, 0, 48, 60};
	skinConfColor["bottomBarBg"] = (RGBAColor){44, 129, 213, 255};
	skinConfColor["selectionBg"] = (RGBAColor){255, 255, 255, 204};
	skinConfColor["previewBg"] = (RGBAColor){253, 1, 252, 0};
	skinConfColor["messageBoxBg"] = (RGBAColor){255, 255, 255, 255};
	skinConfColor["messageBoxBorder"] = (RGBAColor){80, 80, 80, 255};
	skinConfColor["messageBoxSelection"] = (RGBAColor){160, 160, 160, 255};
	skinConfColor["font"] = (RGBAColor){255, 255, 255, 255};
	skinConfColor["fontOutline"] = (RGBAColor){0, 0, 0, 192};
	skinConfColor["fontAlt"] = (RGBAColor){253, 1, 252, 0};
	skinConfColor["fontAltOutline"] = (RGBAColor){253, 1, 252, 0};

	// load skin settings
	skin = skin + "/skin.conf";

	ifstream f(skin, std::ios_base::in);
	if (!f.is_open()) {
		INFO("File not found: %s. Using default values.", skin.c_str());
	} else {
		string line;
		while (getline(f, line, '\n')) {
			line = trim(line);
			string::size_type pos = line.find("=");
			string name = trim(line.substr(0, pos));
			string value = trim(line.substr(pos + 1));

			if (value.length() > 0) {
				if (value.length() > 1 && value.at(0) == '"' && value.at(value.length() - 1) == '"') {
					skinConfStr[name] = value.substr(1, value.length() - 2);
				} else if (value.at(0) == '#') {
					skinConfColor[name] = strtorgba(value);
				} else if (name.length() > 6 && name.substr(name.length() - 6, 5) == "Color") {
					value += name.substr(name.length() - 1);
					name = name.substr(0, name.length() - 6);
					if (name == "selection" || name == "topBar" || name == "bottomBar" || name == "messageBox") name += "Bg";
					if (value.substr(value.length() - 1) == "R") skinConfColor[name].r = atoi(value.c_str());
					if (value.substr(value.length() - 1) == "G") skinConfColor[name].g = atoi(value.c_str());
					if (value.substr(value.length() - 1) == "B") skinConfColor[name].b = atoi(value.c_str());
					if (value.substr(value.length() - 1) == "A") skinConfColor[name].a = atoi(value.c_str());
				} else {
					skinConfInt[name] = atoi(value.c_str());
				}
			}
		}
		f.close();
	}

	// (poor) HACK: ensure some colors have a default value
	if (skinConfColor["fontAlt"].r == 253 && skinConfColor["fontAlt"].g == 1 && skinConfColor["fontAlt"].b == 252 && skinConfColor["fontAlt"].a == 0) {
		skinConfColor["fontAlt"] = skinConfColor["font"];
	}
	if (skinConfColor["fontAltOutline"].r == 253 && skinConfColor["fontAltOutline"].g == 1 && skinConfColor["fontAltOutline"].b == 252 && skinConfColor["fontAltOutline"].a == 0) {
		skinConfColor["fontAltOutline"] = skinConfColor["fontOutline"];
	}
	if (skinConfColor["previewBg"].r == 253 && skinConfColor["previewBg"].g == 1 && skinConfColor["previewBg"].b == 252 && skinConfColor["previewBg"].a == 0) {
		skinConfColor["previewBg"] = skinConfColor["topBarBg"];
		skinConfColor["previewBg"].a == 170;
	}

	// prevents breaking current skin until they are updated
	if (!skinConfInt["fontSizeTitle"] && skinConfInt["titleFontSize"] > 0) skinConfInt["fontSizeTitle"] = skinConfInt["titleFontSize"];

	evalIntConf(&skinConfInt["sectionBarSize"], 40, 1, platform->w);
	evalIntConf(&skinConfInt["bottomBarHeight"], 16, 1, platform->h);
	evalIntConf(&skinConfInt["previewWidth"], 128, 1, platform->w);
	evalIntConf(&skinConfInt["fontSize"], 12, 6, 60);
	evalIntConf(&skinConfInt["fontSizeTitle"], 20, 6, 60);
	evalIntConf(&skinConfInt["sectionBar"], SB_CLASSIC, 0, 5);
	evalIntConf(&skinConfInt["linkCols"], 4, 1, 8);
	evalIntConf(&skinConfInt["linkRows"], 4, 1, 8);

	initFont();
}

void GMenu2X::skinMenu() {
	bool save = false;
	int selected = 0;
	string initSkin = confStr["skin"];
	string prevSkin = "/";

	vector<string> skins;

	FileLister fl;
	fl.showFullPath = true;
	fl.showDirectories = true;
	fl.showFiles = false;
	fl.addExclude("..");
	fl.addExclude("Default");
	fl.browse(data_path("skins"));
	skins = fl.getDirectories();
	fl.browse(home_path("skins"));
	skins.insert(skins.end(), fl.getDirectories().begin(), fl.getDirectories().end());
	skins.insert(skins.begin(), data_path("skins/Default"));

	vector<string> wpLabel;
	wpLabel.push_back(">>");
	string tmp = ">>";

	vector<string> sbStr;
	sbStr.push_back("OFF");
	sbStr.push_back("Left");
	sbStr.push_back("Bottom");
	sbStr.push_back("Right");
	sbStr.push_back("Top");
	sbStr.push_back("Classic");
	int sbPrev = skinConfInt["sectionBar"];
	string sectionBar = sbStr[skinConfInt["sectionBar"]];

	int linkColsPrev = skinConfInt["linkCols"];
	int linkRowsPrev = skinConfInt["linkRows"];

	vector<string> bgScale;
	bgScale.push_back("Original");
	bgScale.push_back("Crop");
	bgScale.push_back("Aspect");
	bgScale.push_back("Stretch");
	string bgScalePrev = confStr["bgscale"];

	vector<string> bdStr;
	bdStr.push_back("OFF");
	bdStr.push_back("Menu only");
	bdStr.push_back("Dialog only");
	bdStr.push_back("Menu & Dialog");
	int bdPrev = confInt["skinBackdrops"];
	string skinBackdrops = bdStr[confInt["skinBackdrops"]];

	vector<string> skinFont;
	skinFont.push_back("Skin");
	skinFont.push_back("Default");
	string skinFontPrev = confStr["skinFont"];

	vector<string> previewMode;
	previewMode.push_back("Miniature");
	previewMode.push_back("Backdrop");

	vector<string> wallpapers;

	fl.showDirectories = false;
	fl.showFiles = true;
	fl.setFilter(".png,.jpg,.jpeg,.bmp");

	do {
		if (prevSkin != confStr["skin"] || skinFontPrev != confStr["skinFont"]) {
			prevSkin = confStr["skin"];
			skinFontPrev = confStr["skinFont"];

			setSkin(confStr["skin"], false);
			sectionBar = sbStr[skinConfInt["sectionBar"]];

			wallpapers.clear();

			if (confStr["skin"] != data_path("skins/Default")) {
				fl.browse(confStr["skin"] + "/wallpapers");
				wallpapers.insert(wallpapers.end(), fl.getFiles().begin(), fl.getFiles().end());
			}

			fl.browse(data_path("skins/Default/wallpapers"));
			wallpapers.insert(wallpapers.end(), fl.getFiles().begin(), fl.getFiles().end());

			sc.del("skin:icons/skin.png");
			sc.del("skin:imgs/buttons/left.png");
			sc.del("skin:imgs/buttons/right.png");
			sc.del("skin:imgs/buttons/a.png");

			confStr["wallpaper"] = wallpapers.at(0);
		}

		sc.del(confStr["wallpaper"]);
		setBackground(bg, confStr["wallpaper"]);

		SettingsDialog sd(this, /*ts,*/ tr["Skin"], "skin:icons/skin.png");
		sd.selected = selected;
		sd.allowCancel = false;
		sd.addSetting(new MenuSettingMultiString(this, tr["Skin"], tr["Set the skin used by GMenuNX"], &confStr["skin"], skins, MakeDelegate(this, &GMenu2X::updateSkin), MakeDelegate(this, &GMenu2X::changeSkin), MakeDelegate(this, &GMenu2X::basenameFormatter)));
		sd.addSetting(new MenuSettingMultiString(this, tr["Wallpaper"], tr["Select an image to use as a wallpaper"], &confStr["wallpaper"], wallpapers, MakeDelegate(this, &GMenu2X::updateSkin), MakeDelegate(this, &GMenu2X::changeWallpaper), MakeDelegate(this, &GMenu2X::basenameFormatter)));
		sd.addSetting(new MenuSettingMultiString(this, tr["Background"], tr["How to scale wallpaper, backdrops and game art"], &confStr["bgscale"], bgScale, MakeDelegate(this, &GMenu2X::updateSkin)));
		sd.addSetting(new MenuSettingMultiString(this, tr["Preview mode"], tr["How to show image preview and game art"], &confStr["previewMode"], previewMode));
		sd.addSetting(new MenuSettingMultiString(this, tr["Skin colors"], tr["Customize skin colors"], &tmp, wpLabel, MakeDelegate(this, &GMenu2X::updateSkin), MakeDelegate(this, &GMenu2X::skinColors)));
		sd.addSetting(new MenuSettingMultiString(this, tr["Skin backdrops"], tr["Automatic load backdrops from skin pack"], &skinBackdrops, bdStr));
		sd.addSetting(new MenuSettingMultiString(this, tr["Font face"], tr["Override the skin font face"], &confStr["skinFont"], skinFont, MakeDelegate(this, &GMenu2X::updateSkin)));
		sd.addSetting(new MenuSettingInt(this, tr["Font size"], tr["Size of text font"], &skinConfInt["fontSize"], 12, 6, 60));
		sd.addSetting(new MenuSettingInt(this, tr["Title font size"], tr["Size of title's text font"], &skinConfInt["fontSizeTitle"], 20, 6, 60));
		sd.addSetting(new MenuSettingMultiString(this, tr["Section bar layout"], tr["Set the layout and position of the Section Bar"], &sectionBar, sbStr));
		sd.addSetting(new MenuSettingInt(this, tr["Section bar size"], tr["Size of section and top bar"], &skinConfInt["sectionBarSize"], 40, 1, platform->w));
		sd.addSetting(new MenuSettingInt(this, tr["Bottom bar height"], tr["Height of bottom bar"], &skinConfInt["bottomBarHeight"], 16, 1, platform->h));
		sd.addSetting(new MenuSettingInt(this, tr["Menu columns"], tr["Number of columns of links in main menu"], &skinConfInt["linkCols"], 4, 1, 8));
		sd.addSetting(new MenuSettingInt(this, tr["Menu rows"], tr["Number of rows of links in main menu"], &skinConfInt["linkRows"], 4, 1, 8));
		sd.addSetting(new MenuSettingBool(this, tr["Link label"], tr["Show link labels in main menu"], &skinConfInt["linkLabel"]));
		sd.addSetting(new MenuSettingBool(this, tr["Section label"], tr["Show the active section label in main menu"], &skinConfInt["sectionLabel"]));
		sd.exec();

		selected = sd.selected;
		save = sd.save;
	} while (!save);

	if (skinBackdrops == "OFF") confInt["skinBackdrops"] = BD_OFF;
	else if (skinBackdrops == "Menu & Dialog") confInt["skinBackdrops"] = BD_MENU | BD_DIALOG;
	else if (skinBackdrops == "Menu only") confInt["skinBackdrops"] = BD_MENU;
	else if (skinBackdrops == "Dialog only") confInt["skinBackdrops"] = BD_DIALOG;

	if (sectionBar == "OFF") skinConfInt["sectionBar"] = SB_OFF;
	else if (sectionBar == "Right") skinConfInt["sectionBar"] = SB_RIGHT;
	else if (sectionBar == "Top") skinConfInt["sectionBar"] = SB_TOP;
	else if (sectionBar == "Bottom") skinConfInt["sectionBar"] = SB_BOTTOM;
	else if (sectionBar == "Left") skinConfInt["sectionBar"] = SB_LEFT;
	else skinConfInt["sectionBar"] = SB_CLASSIC;

	writeSkinConfig();
	writeConfig();

	if (
		bdPrev != confInt["skinBackdrops"] ||
		initSkin != confStr["skin"] ||
		bgScalePrev != confStr["bgscale"] ||
		linkColsPrev != skinConfInt["linkCols"] ||
		linkRowsPrev != skinConfInt["linkRows"] ||
		sbPrev != skinConfInt["sectionBar"]
	) quit();
}

void GMenu2X::skinColors() {
	bool save = false;
	do {
		setSkin(confStr["skin"], false);

		SettingsDialog sd(this, /*ts,*/ tr["Skin Colors"], "skin:icons/skin.png");
		sd.allowCancel = false;
		sd.addSetting(new MenuSettingRGBA(this, tr["Top/Section Bar"], tr["Color of the top and section bar"], &skinConfColor["topBarBg"]));
		sd.addSetting(new MenuSettingRGBA(this, tr["List Body"], tr["Color of the list body"], &skinConfColor["listBg"]));
		sd.addSetting(new MenuSettingRGBA(this, tr["Bottom Bar"], tr["Color of the bottom bar"], &skinConfColor["bottomBarBg"]));
		sd.addSetting(new MenuSettingRGBA(this, tr["Selection"], tr["Color of the selection and other interface details"], &skinConfColor["selectionBg"]));
		sd.addSetting(new MenuSettingRGBA(this, tr["Box Art"], tr["Color of the box art background"], &skinConfColor["previewBg"]));
		sd.addSetting(new MenuSettingRGBA(this, tr["Message Box"], tr["Background color of the message box"], &skinConfColor["messageBoxBg"]));
		sd.addSetting(new MenuSettingRGBA(this, tr["Msg Box Border"], tr["Border color of the message box"], &skinConfColor["messageBoxBorder"]));
		sd.addSetting(new MenuSettingRGBA(this, tr["Msg Box Selection"], tr["Color of the selection of the message box"], &skinConfColor["messageBoxSelection"]));
		sd.addSetting(new MenuSettingRGBA(this, tr["Font"], tr["Color of the font"], &skinConfColor["font"]));
		sd.addSetting(new MenuSettingRGBA(this, tr["Font Outline"], tr["Color of the font's outline"], &skinConfColor["fontOutline"]));
		sd.addSetting(new MenuSettingRGBA(this, tr["Alt Font"], tr["Color of the alternative font"], &skinConfColor["fontAlt"]));
		sd.addSetting(new MenuSettingRGBA(this, tr["Alt Font Outline"], tr["Color of the alternative font outline"], &skinConfColor["fontAltOutline"]));
		sd.exec();
		save = sd.save;
	} while (!save);
	writeSkinConfig();
}

void GMenu2X::about() {
	vector<string> text;
	TextDialog td(this, "GMenuNX", tr["Build:"] + " " + __DATE__ + " " + __TIME__, "skin:icons/about.png");
	td.appendFile(data_path("about.txt"));
	td.exec();
}

void GMenu2X::viewLog() {
	string logfile = home_path("log.txt");
	if (!file_exists(logfile)) return;

	TextDialog td(this, tr["Log Viewer"], tr["Last launched program's output"], "skin:icons/ebook.png");
	td.appendFile(logfile);
	td.exec();

	MessageBox mb(this, tr["Delete the log file?"], "skin:icons/ebook.png");
	mb.setButton(MANUAL, tr["Delete and disable"]);
	mb.setButton(CONFIRM, tr["Delete"]);
	mb.setButton(CANCEL,  tr["No"]);
	int res = mb.exec();

	switch (res) {
		case MANUAL:
			confInt["outputLogs"] = false;

		case CONFIRM:
			unlink(logfile.c_str());
			sync();
			initMenu();
			break;
	}
}

void GMenu2X::changeWallpaper() {
	WallpaperDialog wp(this, tr["Wallpaper"], tr["Select an image to use as a wallpaper"], "skin:icons/wallpaper.png");
	if (wp.exec() && confStr["wallpaper"] != wp.wallpaper) {
		confStr["wallpaper"] = wp.wallpaper;
	}
}

void GMenu2X::changeSkin() {
	SkinDialog sd(this, tr["skin"], tr["Set the skin used by GMenuNX"], "skin:icons/skin.png");
	if (sd.exec() && confStr["skin"] != sd.skin) {
		confStr["skin"] = sd.skin;
	}
}

void GMenu2X::showManual() {
	string linkTitle = menu->getLinkApp()->getTitle();
	string linkDescription = menu->getLinkApp()->getDescription();
	string linkIcon = menu->getLinkApp()->getIcon();
	string linkManual = menu->getLinkApp()->getManualPath();
	string linkBackdrop = confInt["skinBackdrops"] | BD_DIALOG ? menu->getLinkApp()->getBackdropPath() : "";
	string linkExec = menu->getLinkApp()->getExec();

	if (linkManual == "") return;

	TextDialog td(this, linkTitle, linkDescription, linkIcon); //, linkBackdrop);

	if (file_exists(linkManual)) {
		string ext = linkManual.substr(linkManual.size() - 4, 4);
		if (ext == ".png" || ext == ".bmp" || ext == ".jpg" || ext == "jpeg") {
			ImageViewerDialog im(this, linkTitle, linkDescription, linkIcon, linkManual);
			im.exec();
			return;
		}

		td.appendFile(linkManual);
	} else if (!platform->opk.empty() && file_ext(linkExec, true) == ".opk") {
		void *buf; size_t len;
		struct OPK *opk = opk_open(linkExec.c_str());

		if (!opk) {
			ERROR("Unable to open OPK");
			return;
		}

		if (opk_extract_file(opk, linkManual.c_str(), &buf, &len) < 0) {
			ERROR("Unable to extract file: %s\n", linkManual.c_str());
			return;
		}

		opk_close(opk);

		char* str = strdup((const char*)buf);
		str[len] = 0;

		td.appendText(str);
	} else {
		return;
	}

	td.exec();
}

void GMenu2X::explorer() {
	BrowseDialog bd(this, tr["Explorer"], tr["Select a file or application"]);
	bd.showDirectories = true;
	bd.showFiles = true;

	while (bd.exec(confStr["explorerLastDir"])) {
		confStr["explorerLastDir"] = bd.getDir();

		string ext = bd.getExt(bd.selected);
		if (ext == ".jpg" || ext == ".jpeg" || ext == ".png" || ext == ".gif" || ext == ".bmp") {
			ImageViewerDialog im(this, tr["Image viewer"], bd.getFile(bd.selected), "icons/explorer.png", bd.getPath(bd.selected));
			im.exec();
		} else if (ext == ".txt" || ext == ".conf" || ext == ".me" || ext == ".md" || ext == ".xml" || ext == ".log" || ext == ".ini") {
			TextDialog td(this, tr["Text viewer"], bd.getFile(bd.selected), "skin:icons/ebook.png");
			td.appendFile(bd.getPath(bd.selected));
			td.exec();
		} else if (platform->ipk && ext == ".ipk" && file_exists("/usr/bin/opkg")) {
			ipkInstall(bd.getPath(bd.selected));
		} else if (!platform->opk.empty() && ext == ".opk") {
			opkInstall(bd.getPath(bd.selected));
		} else if (ext == ".sh") {
			TerminalDialog td(this, tr["Terminal"], "sh " + cmdclean(bd.getFileName(bd.selected)), "skin:icons/terminal.png");
			td.exec(bd.getPath(bd.selected));
		} else if (ext == ".zip" && file_exists("/usr/bin/unzip") && (bd.getFile(bd.selected).rfind("gmenu2x-skin-", 0) == 0) || (bd.getFile(bd.selected).rfind("gmenunx-skin-", 0) == 0)) {
			string path = bd.getPath(bd.selected);
			string skinname = base_name(path, true).substr(13); // strip gmenu2x-skin- and .zip
			if (skinname.size() > 1) {
				TerminalDialog td(this, tr["Skin installer"], tr["Installing skin %s"], "skin:icons/skin.png");
				string cmd = "rm -rf \"" + home_path("skins/") + skinname + "/\"; mkdir -p \"" + home_path("skins/") + skinname + "/\"; unzip \"" + path + "\" -d \"" + home_path("skins/") + skinname + "/\"; if [ `ls \"" + home_path("skins/") + skinname + "\" | wc -l` == 1 ]; then subdir=`ls \"" + home_path("skins/") + skinname + "\"`; mv \"" + home_path("skins/") + skinname + "\"/$subdir/* \"" + home_path("skins/") + skinname + "/\"; rmdir \"" + home_path("skins/") + skinname + "\"/$subdir; fi; sync";
				td.exec(cmd);
				setSkin(skinname, false);
			}
		} else if (ext == ".zip" && file_exists("/usr/bin/unzip")) {
			TerminalDialog td(this, tr["Zip content"], bd.getFileName(bd.selected), "skin:icons/terminal.png");
			td.exec("unzip -l " + cmdclean(bd.getPath(bd.selected)));
		} else {
			string command = cmdclean(bd.getPath(bd.selected));
			string params = "";

			if (confInt["outputLogs"]) {
				if (file_exists("/usr/bin/gdb")) {
					params = "-batch -ex \"run\" -ex \"bt\" --args " + command;
					command = "gdb";
				}
				params += " 2>&1 | tee " + cmdclean(home_path("log.txt"));
			}

			LinkApp *link = new LinkApp(this, "explorer.lnk~");
			link->setExec(command);
			link->setParams(params);
			link->setIcon("skin:icons/terminal.png");
			link->setTitle(bd.getFile(bd.selected));
			link->launch();
			return;
		}
	}
}

bool GMenu2X::saveScreenshot(string path) {
	if (file_exists("/usr/bin/fbgrab")) {
		path = unique_filename(path + "/screenshot", ".png");
		path = "/usr/bin/fbgrab " + path;
		return system(path.c_str()) == 0;
	}

	path = unique_filename(path + "/screenshot", ".bmp");
	return SDL_SaveBMP(s->raw, path.c_str()) == 0;
}

void GMenu2X::poweroffDialog() {
	MessageBox mb(this, tr["Poweroff or reboot the device?"], "skin:icons/exit.png");
	mb.setButton(SECTION_NEXT, tr["Reboot"]);
	mb.setButton(CONFIRM, tr["Poweroff"]);
	mb.setButton(CANCEL,  tr["Cancel"]);
	int res = mb.exec();
	switch (res) {
		case CONFIRM: {
			s->box(0, 0, platform->w, platform->h, 0, 0, 0, 220);
			s->write(font, tr["Poweroff"], platform->w / 2, platform->h / 2, HAlignCenter | VAlignMiddle);
			s->flip();
			setVolume(0);
			quit(false);
			sync();
			execlp("/sbin/poweroff", "/sbin/poweroff", NULL);
			break;
		}
		case SECTION_NEXT: {
			s->box(0, 0, platform->w, platform->h, 0, 0, 0, 220);
			s->write(font, tr["Rebooting"], platform->w / 2, platform->h / 2, HAlignCenter | VAlignMiddle);
			s->flip();
			setVolume(0);
			quit(false);
			sync();
			execlp("/sbin/reboot", "/sbin/reboot", NULL);
			break;
		}
	}
}

void GMenu2X::umountSdDialog() {
	BrowseDialog bd(this, tr["Umount"], tr["Umount external media device"], "skin:icons/eject.png");
	bd.showDirectories = true;
	bd.showFiles = false;
	bd.allowDirUp = false;
	bd.allowEnterDirectory = false;
	bd.exec("/media");
}

void GMenu2X::quickSearch() {
	if (confInt["skinBackdrops"] & BD_DIALOG) {
		setBackground(bg, currBackdrop);
	} else {
		setBackground(bg, confStr["wallpaper"]);
	}
	SearchDialog sd(this);
	sd.exec();
}

static string sanitizeTabField(string s) {
	s = strreplace(s, "\t", " ");
	s = strreplace(s, "\r", " ");
	s = strreplace(s, "\n", " ");
	return trim(s);
}

void GMenu2X::addRecent(LinkApp *link, const string &selectedFile, const string &dir, const string &resolvedParams) {
	if (!link) return;
	if (confInt["showRecents"] == 0) return;

	// Skip non-game system/utility launches when no ROM file was selected
	string curSec = (menu != NULL) ? menu->getSection() : "";
	if (selectedFile.empty()) {
		if (curSec == "settings" || curSec == "applications") return;
		if (!link->getSelectorDir().empty()) return; // bare emulator launch without a ROM
	}

	string rTitle = selectedFile.empty() ? link->getTitle() : clean_rom_title(selectedFile, true);
	if (rTitle.empty()) rTitle = selectedFile.empty() ? link->getTitle() : base_name(selectedFile, true);
	string rDesc  = selectedFile.empty() ? link->getDescription() : link->getTitle();
	string rIcon  = link->getIcon().empty() ? link->getIconPath() : link->getIcon();
	string rExec  = link->getExec();
	string rParams = resolvedParams;
	int rClock = link->getCPU();
	int rScale = link->getScaleMode();

	if (rExec.empty()) return;

	string dedupKey = lowercase(rExec + "|" + rParams);
	string newLine = sanitizeTabField(rTitle) + "\t"
	               + sanitizeTabField(rDesc) + "\t"
	               + sanitizeTabField(rIcon) + "\t"
	               + sanitizeTabField(rExec) + "\t"
	               + sanitizeTabField(rParams) + "\t"
	               + std::to_string(rClock) + "\t"
	               + std::to_string(rScale);

	vector<string> lines;
	lines.push_back(newLine);

	string path = home_path("recents.conf");
	ifstream in(path.c_str(), std::ios_base::in);
	if (in.is_open()) {
		string line;
		while (getline(in, line)) {
			if (line.empty()) continue;
			vector<string> cols;
			split(cols, line, "\t");
			if (cols.size() < 5) continue;
			string key = lowercase(cols[3] + "|" + cols[4]);
			if (key == dedupKey) continue;
			lines.push_back(line);
			if (lines.size() >= 24) break;
		}
		in.close();
	}

	ofstream out(path.c_str(), std::ios_base::out | std::ios_base::trunc);
	if (out.is_open()) {
		for (size_t i = 0; i < lines.size(); i++) {
			out << lines[i] << "\n";
		}
		out.close();
		sync();
	}
}

void GMenu2X::addSelectedToFavourites() {
	LinkApp *la = menu->getLinkApp();
	if (!la) return;

	menu->addSection("favourites");
	string favTitle = la->getTitle();
	string safeTitle = strreplace(favTitle, "/", "_");
	string linkpath = home_path("sections/favourites/") + safeTitle + "." + base_name(la->getExec(), true) + ".lnk";

	if (file_exists(linkpath)) {
		MessageBox mb(this, tr["Already in Favourites"]);
		mb.setAutoHide(800);
		mb.exec();
		return;
	}

	LinkApp *fav = new LinkApp(this, linkpath.c_str());
	fav->setExec(la->getExec());
	fav->setTitle(favTitle);
	fav->setDescription(la->getDescription());
	fav->setIcon(la->getIcon().empty() ? la->getIconPath() : la->getIcon());
	fav->setParams(la->getParams());
	fav->setCPU(la->getCPU());
	fav->setScaleMode(la->getScaleMode());
	fav->setSelectorDir(la->getSelectorDir());
	fav->setSelectorFilter(la->getSelectorFilter());
	fav->setSelectorScreens(la->getSelectorScreens());
	fav->setAliasFile(la->getAliasFile());
	fav->save();
	sync();

	int favSec = menu->getSectionIndexByName("favourites");
	if (favSec >= 0) {
		menu->sectionLinks(favSec)->push_back(fav);
		menu->sortFavourites();
	} else {
		delete fav;
	}

	MessageBox mb(this, tr["Added to Favourites"] + ":\n" + favTitle);
	mb.setAutoHide(900);
	mb.exec();
}

void GMenu2X::removeSelectedRecent() {
	if (menu->getSection() != "recents" || menu->getLinkApp() == NULL) return;
	LinkApp *la = menu->getLinkApp();
	string targetKey = lowercase(la->getExec() + "|" + la->getParams());

	string path = home_path("recents.conf");
	vector<string> lines;
	ifstream in(path.c_str(), std::ios_base::in);
	if (in.is_open()) {
		string line;
		while (getline(in, line)) {
			if (line.empty()) continue;
			vector<string> cols;
			split(cols, line, "\t");
			if (cols.size() < 5) continue;
			if (lowercase(cols[3] + "|" + cols[4]) == targetKey) continue;
			lines.push_back(line);
		}
		in.close();
	}

	ofstream out(path.c_str(), std::ios_base::out | std::ios_base::trunc);
	if (out.is_open()) {
		for (size_t i = 0; i < lines.size(); i++) out << lines[i] << "\n";
		out.close();
		sync();
	}
	menu->reloadRecents();
}

void GMenu2X::clearRecents() {
	MessageBox mb(this, tr["Clear all recent games?"]);
	mb.setButton(CONFIRM, tr["Yes"]);
	mb.setButton(CANCEL, tr["No"]);
	if (mb.exec() != CONFIRM) return;
	unlink(home_path("recents.conf").c_str());
	sync();
	menu->reloadRecents();
}

void GMenu2X::showPlaytime() {
	vector<PlayStatEntry> top = playStats.getTopPlayed(50);
	uint32_t total = playStats.getTotalSeconds();

	string subtitle = tr["Total"] + ": " + (total > 0 ? PlayStats::formatDuration(total) : string("0m"));
	TextDialog td(this, tr["Playtime"], subtitle, "skin:icons/ebook.png");

	if (top.empty()) {
		td.appendText("No playtime recorded yet.\n\nLaunch games and play to start tracking playtime and launch counts automatically.");
	} else {
		stringstream ss;
		ss << "Total tracked playtime: " << PlayStats::formatDuration(total) << "\n";
		ss << "--------------------------------\n";
		for (size_t i = 0; i < top.size(); i++) {
			string t = clean_rom_title(top[i].title, false);
			if (t.empty()) t = top[i].title;
			ss << (i + 1) << ". " << t << "\n";
			ss << "   " << PlayStats::formatDuration(top[i].totalSeconds)
			   << " (" << top[i].launches << (top[i].launches == 1 ? " launch" : " launches") << ")\n";
		}
		td.appendText(ss.str());
	}
	td.exec();
}

void GMenu2X::checkLowBattery() {
	if (!platform->battery || confInt["lowBattAlert"] == 0) return;
	int pct = input->battery_pct;
	if (pct < 0 || pct >= 22) {
		lowBattWarnLevel = 0;
		return;
	}
	if (pct <= 5 && lowBattWarnLevel < 2) {
		lowBattWarnLevel = 2;
		MessageBox mb(this, tr["Critical Battery"] + " (" + std::to_string(pct) + "%)\n" + tr["Plug in charger now!"], "skin:imgs/battery/0.png");
		mb.setAutoHide(2500);
		mb.exec();
	} else if (pct <= 15 && lowBattWarnLevel < 1) {
		lowBattWarnLevel = 1;
		MessageBox mb(this, tr["Low Battery"] + " (" + std::to_string(pct) + "%)\n" + tr["Save your progress soon!"], "skin:imgs/battery/1.png");
		mb.setAutoHide(2200);
		mb.exec();
	}
}

void GMenu2X::enableUsbNetwork() {
	if (platform->udc) {
		system("rmmod g_file_storage 2>/dev/null; "
		       "if ! lsmod | grep -q '^g_ether '; then "
		       "modprobe g_ether host_addr=02:97:00:00:00:02 dev_addr=02:97:00:00:00:01 || /usr/bin/retrofw network on; "
		       "fi; "
		       "ifup usb0 2>/dev/null; "
		       "if [ -w /sys/devices/platform/musb_hdrc.0/uh_notify ]; then "
		       "echo auto > /sys/devices/platform/musb_hdrc.0/uh_notify; "
		       "fi");
		inetIcon = "skin:imgs/inet.png";
		powerManager->setSuspendTimeout(0);
		powerManager->setPowerTimeout(0);

		string cable = "";
		ifstream f("/sys/devices/platform/musb_hdrc.0/uh_cable");
		if (f.is_open()) {
			getline(f, cable);
			cable = trim(cable);
			f.close();
		}

		string msg = tr["USB Network ON"] + "\n169.254.1.1 (FTP / Telnet)";
		if (!cable.empty()) msg += "\nUSB cable: " + cable;
		MessageBox mb(this, msg, "skin:icons/usb.png");
		mb.setAutoHide(2500);
		mb.exec();
	}
}

void GMenu2X::togglePerfHud() {
	if (confStr["perfHud"] == "OFF" || confStr["perfHud"].empty()) {
		string preferred = confStr["perfHudLast"];
		if (preferred.empty() || preferred == "OFF") preferred = "Top-Left";
		confStr["perfHud"] = preferred;
	} else {
		confStr["perfHudLast"] = confStr["perfHud"];
		confStr["perfHud"] = "OFF";
	}
	writeConfig();
	MessageBox mb(this, tr["Performance HUD"] + ": " + confStr["perfHud"]);
	mb.setAutoHide(600);
	mb.exec();
}

void GMenu2X::cycleFavSort() {
	string cur = confStr["favSort"];
	if (cur == "A-Z") confStr["favSort"] = "Most Played";
	else if (cur == "Most Played") confStr["favSort"] = "Recently Played";
	else if (cur == "Recently Played") confStr["favSort"] = "Custom";
	else confStr["favSort"] = "A-Z";
	writeConfig();
	menu->sortFavourites();
	MessageBox mb(this, tr["Favourites sort"] + ": " + confStr["favSort"]);
	mb.setAutoHide(800);
	mb.exec();
}

void GMenu2X::favPinTop() {
	menu->pinFavouriteToTop();
}

void GMenu2X::favMovePrev() {
	menu->moveFavourite(-1);
}

void GMenu2X::favMoveNext() {
	menu->moveFavourite(1);
}

void GMenu2X::contextMenu() {
	vector<MenuOption> options;
	options.push_back((MenuOption){tr["Quick Search"], MakeDelegate(this, &GMenu2X::quickSearch)});
	string hudLabel = (confStr["perfHud"] == "OFF" || confStr["perfHud"].empty())
	                  ? (tr["Perf HUD"] + ": OFF")
	                  : (tr["Perf HUD"] + ": ON (" + confStr["perfHud"] + ")");
	options.push_back((MenuOption){hudLabel, MakeDelegate(this, &GMenu2X::togglePerfHud)});
	if (platform->udc) {
		options.push_back((MenuOption){tr["USB Network (FTP)"], MakeDelegate(this, &GMenu2X::enableUsbNetwork)});
	}

	if (menu->getSection() == "recents") {
		if (menu->getLinkApp() != NULL) {
			options.push_back((MenuOption){tr["Add to Favourites"], MakeDelegate(this, &GMenu2X::addSelectedToFavourites)});
			options.push_back((MenuOption){tr["Remove from Recents"], MakeDelegate(this, &GMenu2X::removeSelectedRecent)});
		}
		if (menu->sectionLinks() != NULL && !menu->sectionLinks()->empty()) {
			options.push_back((MenuOption){tr["Clear Recents"], MakeDelegate(this, &GMenu2X::clearRecents)});
		}
		MessageBox mb(this, options);
		return;
	}

	if (menu->getSection() == "favourites") {
		options.push_back((MenuOption){tr["Sort"] + ": " + confStr["favSort"], MakeDelegate(this, &GMenu2X::cycleFavSort)});
		if (menu->getLinkApp() != NULL) {
			options.push_back((MenuOption){tr["Pin to Top"], MakeDelegate(this, &GMenu2X::favPinTop)});
			options.push_back((MenuOption){tr["Move Earlier"], MakeDelegate(this, &GMenu2X::favMovePrev)});
			options.push_back((MenuOption){tr["Move Later"], MakeDelegate(this, &GMenu2X::favMoveNext)});
		}
	}

	if (menu->getLinkApp() != NULL) {
		if (menu->getSection() != "favourites" && menu->getSection() != "settings") {
			options.push_back((MenuOption){tr["Add to Favourites"], MakeDelegate(this, &GMenu2X::addSelectedToFavourites)});
		}
		options.push_back((MenuOption){tr["Edit"] + " " + menu->getLink()->getTitle(), MakeDelegate(this, &GMenu2X::editLink)});
		options.push_back((MenuOption){tr["Delete"] + " " + menu->getLink()->getTitle(), MakeDelegate(this, &GMenu2X::deleteLink)});
	}

	options.push_back((MenuOption){tr["Add link"], 			MakeDelegate(this, &GMenu2X::addLink)});
	options.push_back((MenuOption){tr["Add section"],		MakeDelegate(this, &GMenu2X::addSection)});
	options.push_back((MenuOption){tr["Rename section"],		MakeDelegate(this, &GMenu2X::renameSection)});
	options.push_back((MenuOption){tr["Delete section"],		MakeDelegate(this, &GMenu2X::deleteSection)});

	if (!platform->opk.empty()) {
		options.push_back((MenuOption){tr["Update package links"],	MakeDelegate(this, &GMenu2X::pkgScanner)});
	}

	MessageBox mb(this, options);
}

void GMenu2X::addLink() {
	BrowseDialog bd(this, tr["Add link"], tr["Select an application"]);
	bd.showDirectories = true;
	bd.showFiles = true;
	string filter = ".dge,.gpu,.gpe,.sh,.bin,.elf,";

	if (platform->ipk) {
		filter = ".ipk," + filter;
	}

	if (!platform->opk.empty()) {
		filter = ".opk," + filter;
	}

	bd.setFilter(filter);
	while (bd.exec()) {
		string ext = bd.getExt(bd.selected);

		if (platform->ipk && ext == ".ipk" && file_exists("/usr/bin/opkg")) {
			ipkInstall(bd.getPath(bd.selected));
		} else if (!platform->opk.empty() && ext == ".opk") {
			opkInstall(bd.getPath(bd.selected));
		} else if (menu->addLink(bd.getPath(bd.selected))) {
			editLink();
			return;
		}
	}
	sync();
}

void GMenu2X::changeSelectorDir() {
	BrowseDialog bd(this, tr["Selector Path"], tr["Directory to start the selector"]);
	bd.showDirectories = true;
	bd.showFiles = false;
	bd.allowSelectDirectory = true;
	if (bd.exec() && bd.getDir() != "/") {
		confStr["tmp_selector"] = bd.getDir() + "/";
	}
}

void GMenu2X::editLink() {
	if (menu->getLinkApp() == NULL) return;

	vector<string> pathV;
	split(pathV, menu->getLinkApp()->getFile(), "/");
	string oldSection = "";
	if (pathV.size() > 1) oldSection = pathV[pathV.size()-2];
	string newSection = oldSection;

	string linkExec = menu->getLinkApp()->getExec();
	string linkTitle = menu->getLinkApp()->getTitle();
	string linkDescription = menu->getLinkApp()->getDescription();
	string linkIcon = menu->getLinkApp()->getIcon();
	string linkManual = menu->getLinkApp()->getManual();
	string linkParams = menu->getLinkApp()->getParams();
	string linkSelFilter = menu->getLinkApp()->getSelectorFilter();
	string linkSelDir = menu->getLinkApp()->getSelectorDir();
	bool useSelector = !linkSelDir.empty();
	bool linkSelBrowser = menu->getLinkApp()->getSelectorBrowser();
	string linkSelScreens = menu->getLinkApp()->getSelectorScreens();
	string linkSelAliases = menu->getLinkApp()->getAliasFile();
	int linkClock = menu->getLinkApp()->getCPU();
	string linkBackdrop = menu->getLinkApp()->getBackdrop();
	string dialogTitle = tr["Edit"] + " " + linkTitle;
	string dialogIcon = menu->getLinkApp()->getIconPath();
	string linkDir = dir_name(linkExec);
	int linkGamma = menu->getLinkApp()->getGamma();
	// string linkHomeDir = menu->getLinkApp()->getHomeDir();

	vector<string> scaleMode;
	// scaleMode.push_back("Crop");
	scaleMode.push_back("Stretch");
	scaleMode.push_back("Aspect");
	scaleMode.push_back("Original");
	if (((float)(platform->w)/platform->h) != (4.0f/3.0f)) scaleMode.push_back("4:3");
	string linkScaleMode = scaleMode[menu->getLinkApp()->getScaleMode()];

	vector<string> selStr;
	selStr.push_back("OFF");
	selStr.push_back("AUTO");
	if (!linkSelDir.empty())
		selStr.push_back(real_path(linkSelDir) + "/");

	string s = "";
	s += linkSelDir.back();

	if (linkSelDir.empty()) confStr["tmp_selector"] = selStr[0];
	else if (s != "/") confStr["tmp_selector"] = selStr[1];
	else confStr["tmp_selector"] = selStr[2];

	SettingsDialog sd(this, /*ts,*/ dialogTitle, dialogIcon);

	// sd.addSetting(new MenuSettingFile(this,		tr["Executable"],	tr["Application this link points to"], &linkExec, ".dge,.gpu,.gpe,.sh,.bin,.opk,.elf,", linkExec, dialogTitle, dialogIcon));
	sd.addSetting(new MenuSettingString(this,		tr["Title"],			tr["Link title"], &linkTitle, dialogTitle, dialogIcon));
	sd.addSetting(new MenuSettingString(this,		tr["Description"],	tr["Link description"], &linkDescription, dialogTitle, dialogIcon));
	sd.addSetting(new MenuSettingMultiString(this,	tr["Section"],		tr["The section this link belongs to"], &newSection, menu->getSections()));
	sd.addSetting(new MenuSettingString(this,		tr["Parameters"],	tr["Command line arguments to pass to the application"], &linkParams, dialogTitle, dialogIcon));

	sd.addSetting(new MenuSettingImage(this,		tr["Icon"],			tr["Select a custom icon for the link"], &linkIcon, ".png,.bmp,.jpg,.jpeg,.gif", linkExec, dialogTitle, dialogIcon));

	if (platform->cpu_max > platform->cpu_min && platform->cpu_step > 0) {
		sd.addSetting(new MenuSettingInt(this,		tr["CPU Clock"],		tr["CPU clock frequency when launching this link"], &linkClock, platform->cpu_menu, platform->cpu_min, platform->cpu_max, platform->cpu_step));
	}
	// sd.addSetting(new MenuSettingDir(			this, tr["Home Path"],		tr["Set directory as $HOME for this link"], &linkHomeDir, CARD_ROOT, dialogTitle, dialogIcon));

	if (platform->hw_scaler) {
		sd.addSetting(new MenuSettingMultiString(this,	tr["Scale Mode"],	tr["Hardware scaling mode"], &linkScaleMode, scaleMode));
	}

	sd.addSetting(new MenuSettingMultiString(this,	tr["File Selector"],	tr["Use file browser selector"], &confStr["tmp_selector"], selStr, NULL, MakeDelegate(this, &GMenu2X::changeSelectorDir)));
	sd.addSetting(new MenuSettingBool(this,			tr["Show Folders"],	tr["Allow the selector to change directory"], &linkSelBrowser));
	sd.addSetting(new MenuSettingString(this,		tr["File Filter"],	tr["Filter by file extension (separate with commas)"], &linkSelFilter, dialogTitle, dialogIcon));
	sd.addSetting(new MenuSettingDir(this,			tr["Box Art"],		tr["Directory of the box art for the selector"], &linkSelScreens, linkDir, dialogTitle, dialogIcon));
	sd.addSetting(new MenuSettingFile(this,			tr["Aliases"],		tr["File containing a list of aliases for the selector"], &linkSelAliases, ".txt,.dat", linkExec, dialogTitle, dialogIcon));
	sd.addSetting(new MenuSettingImage(this,		tr["Backdrop"],		tr["Select an image backdrop"], &linkBackdrop, ".png,.bmp,.jpg,.jpeg", linkExec, dialogTitle, dialogIcon));
	sd.addSetting(new MenuSettingFile(this,			tr["Manual"],		tr["Select a Manual or Readme file"], &linkManual, ".man.png,.txt,.me", linkExec, dialogTitle, dialogIcon));

	if (platform->gamma) {
		sd.addSetting(new MenuSettingInt(this,		tr["Gamma"],			tr["Gamma value to set when launching this link"], &linkGamma, 50, 0, 100 ));
	}

	if (sd.exec() && sd.edited() && sd.save) {
		menu->getLinkApp()->setExec(linkExec);
		menu->getLinkApp()->setTitle(linkTitle);
		menu->getLinkApp()->setDescription(linkDescription);
		menu->getLinkApp()->setIcon(linkIcon);
		menu->getLinkApp()->setManual(linkManual);
		menu->getLinkApp()->setParams(linkParams);
		menu->getLinkApp()->setSelectorFilter(linkSelFilter);
		menu->getLinkApp()->setSelectorElement(0);

		if (linkSelDir.empty()) linkSelDir = confStr["homePath"];
		if (confStr["tmp_selector"] == "OFF") linkSelDir = "";
		else if (confStr["tmp_selector"] == "AUTO") linkSelDir = real_path(linkSelDir);
		else linkSelDir = confStr["tmp_selector"];

		int scalemode = 0;
		if (linkScaleMode == "Aspect") scalemode = 1;
		else if (linkScaleMode == "Original") scalemode = 2;
		else if (linkScaleMode == "4:3") scalemode = 3;
		menu->getLinkApp()->setScaleMode(scalemode);

		menu->getLinkApp()->setSelectorDir(linkSelDir);
		menu->getLinkApp()->setSelectorBrowser(linkSelBrowser);
		menu->getLinkApp()->setSelectorScreens(linkSelScreens);
		menu->getLinkApp()->setAliasFile(linkSelAliases);
		menu->getLinkApp()->setBackdrop(linkBackdrop);
		menu->getLinkApp()->setCPU(linkClock);
		menu->getLinkApp()->setGamma(linkGamma);

		// if section changed move file and update link->file
		if (oldSection != newSection) {
			vector<string>::const_iterator newSectionIndex = find(menu->getSections().begin(), menu->getSections().end(), newSection);
			if (newSectionIndex == menu->getSections().end()) return;
			string newFileName = home_path("sections/") + newSection + "/" + linkTitle;
			uint32_t x = 2;
			while (file_exists(newFileName)) {
				string id = "";
				stringstream ss; ss << x; ss >> id;
				newFileName = home_path("sections/") + newSection + "/" + linkTitle + id;
				x++;
			}
			rename(menu->getLinkApp()->getFile().c_str(), newFileName.c_str());
			menu->getLinkApp()->renameFile(newFileName);

			INFO("New section: (%i) %s", newSectionIndex - menu->getSections().begin(), newSection.c_str());

			menu->linkChangeSection(menu->getLinkIndex(), menu->getSectionIndex(), newSectionIndex - menu->getSections().begin());
		}
		menu->getLinkApp()->save();
		sync();
	}
	confInt["section"] = menu->getSectionIndex();
	confInt["link"] = menu->getLinkIndex();
	confStr["tmp_selector"] = "";
}

void GMenu2X::deleteLink() {
	int package_type = 0;
	MessageBox mb(this, tr["Delete"] + menu->getLink()->getTitle() + "\n" + tr["THIS CAN'T BE UNDONE"] + "\n" + tr["Are you sure?"], menu->getLink()->getIconPath());
	string package = menu->getLinkApp()->getExec();

	if (!platform->opk.empty() && file_ext(package, true) == ".opk") {
		package_type = 1;
		mb.setButton(MODIFIER, tr["Uninstall OPK"]);
		goto dialog; // shameless use of goto
	}

	if (platform->ipk) {
		package = ipkName(menu->getLinkApp()->getFile());
		if (!package.empty()) {
			package_type = 2;
			mb.setButton(MODIFIER, tr["Uninstall IPK"]);
			goto dialog; // shameless use of goto
		}
	}

	dialog:
	mb.setButton(MANUAL, tr["Delete link"]);
	mb.setButton(CANCEL,  tr["No"]);

	switch (mb.exec()) {
		case MODIFIER:
			if (package_type == 1) {
				unlink(package.c_str());
				menu->deleteSelectedLink();
			} else if (package_type == 2) {
				TerminalDialog td(this, tr["Uninstall package"], "opkg remove " + package, "skin:icons/configure.png");
				td.exec("opkg remove " + package);
			}
			initMenu();
			break;
		case MANUAL:
			menu->deleteSelectedLink();
			break;
		default:
			return;
	}
}

void GMenu2X::addSection() {
	InputDialog id(this, /*ts,*/ tr["Insert a name for the new section"], "", tr["Add section"], "skin:icons/section.png");
	if (id.exec()) {
		// only if a section with the same name does not exist
		if (find(menu->getSections().begin(), menu->getSections().end(), id.getInput()) == menu->getSections().end()) {
			// section directory doesn't exists
			if (menu->addSection(id.getInput())) {
				menu->setSectionIndex(menu->getSections().size() - 1); //switch to the new section
				sync();
			}
		}
	}
}

void GMenu2X::renameSection() {
	InputDialog id(this, /*ts,*/ tr["Insert a new name for this section"], menu->getSection(), tr["Rename section"], menu->getSectionIcon());
	if (id.exec()) {
		menu->renameSection(menu->getSectionIndex(), id.getInput());
		sync();
	}
}

void GMenu2X::deleteSection() {
	MessageBox mb(this, tr["Delete section"] + " '" + menu->getSectionName() + "'\n" + tr["THIS CAN'T BE UNDONE"] + "\n" + tr["Are you sure?"], menu->getSectionIcon());
	mb.setButton(MANUAL, tr["Yes"]);
	mb.setButton(CANCEL,  tr["No"]);
	if (mb.exec() != MANUAL) return;
	if (rmtree(home_path("sections/") + menu->getSection())) {
		menu->deleteSelectedSection();
		sync();
	}
}

void GMenu2X::pkgScanner() {
	PKGScannerDialog od(this, tr["Update package links"], "Scanning packages", "skin:icons/configure.png");
	od.exec();
	initMenu();
}

void GMenu2X::opkInstall(string path) {
	input->update(false);
	bool debug = input->isActive(MENU);

	PKGScannerDialog od(this, tr["Package installer"], tr["Installing"] + " " + base_name(path), "skin:icons/configure.png");
	od.opkpath = path;
	od.exec(debug);
	initMenu();
}

string GMenu2X::ipkName(string cmd) {
	if (!file_exists("/usr/bin/opkg"))
		return "";
	char package[128] = {0,0,0,0,0,0,0,0};
	cmd = "opkg search \"*" + base_name(cmd) + "\" | cut -f1 -d' '";
	FILE *fp = popen(cmd.c_str(), "r");
	if (fp == NULL)
		return "";

	fgets(package, sizeof(package) - 1, fp);
	pclose(fp);

	if (package == NULL)
		return "";

	return trim((string)package);
}

void GMenu2X::ipkInstall(string path) {
	string cmd = "opkg install --force-reinstall --force-overwrite ";
	input->update(false);
	bool debug = input->isActive(MENU);
	if (debug) cmd += "--force-downgrade --force-depends --force-maintainer ";
	TerminalDialog td(this, tr["Package installer"], "opkg install " + base_name(path), "skin:icons/configure.png");
	td.exec(cmd + cmdclean(path));
	system("if [ -d \"$HOME/apps/gmenu2x/sections\" ]; then mkdir -p \"$HOME/.gmenunx/sections\"; cp -r \"$HOME/apps/gmenu2x/sections/\"* \"$HOME/.gmenunx/sections/\"; /*rm -rf \"$HOME/apps/gmenu2x/sections\"*/; fi; sync;");
	initMenu();
}

void GMenu2X::setInputSpeed() {
	input->setInterval(110);
	input->setInterval(240, SECTION_PREV);
	input->setInterval(240, SECTION_NEXT);
	input->setInterval(280, CONFIRM);
	input->setInterval(280, CANCEL);
	input->setInterval(280, MANUAL);
	input->setInterval(280, MODIFIER);
	input->setInterval(240, PAGEUP);
	input->setInterval(240, PAGEDOWN);
}

int GMenu2X::setVolume(int val, bool popup) {
	int volumeStep = 10;

	val = constrain(val, 0, 100);

	if (popup) {
		Surface *bg = new Surface(s);

		powerManager->clearTimer();
		while (true) {
			drawSlider(val, 0, 100, menu->getVolumeIcon(platform->getVolumeMode(val)), bg);

			input->update();

			if (input->isActive(SETTINGS) || input->isActive(CONFIRM) || input->isActive(CANCEL)) {
				break;
			} else if (input->isActive(LEFT) || input->isActive(DEC) || input->isActive(VOLDOWN) || input->isActive(SECTION_PREV)) {
				val = max(0, val - volumeStep);
			} else if (input->isActive(RIGHT) || input->isActive(INC) || input->isActive(VOLUP) || input->isActive(SECTION_NEXT)) {
				val = min(100, val + volumeStep);
			}

			val = constrain(val, 0, 100);
		}

		bg->blit(s, 0, 0);
		s->flip();

		powerManager->resetSuspendTimer();
		confInt["globalVolume"] = val;
	}

	platform->setVolume(val);

	return val;
}

static int stepBacklight(int cur, int dir) {
	static const int levels[] = { 1, 2, 3, 5, 10, 20, 30, 40, 50, 60, 70, 80, 90, 100 };
	static const int n = sizeof(levels) / sizeof(levels[0]);
	if (dir < 0) {
		for (int i = n - 1; i >= 0; i--) {
			if (levels[i] < cur) return levels[i];
		}
		return 1;
	} else {
		for (int i = 0; i < n; i++) {
			if (levels[i] > cur) return levels[i];
		}
		return 100;
	}
}

int GMenu2X::setBacklight(int val, bool popup) {
	if (popup) {
		val = constrain(val, 1, 100);

		Surface *bg = new Surface(s);

		powerManager->clearTimer();
		while (true) {
			drawSlider(val, 0, 100, menu->getBrightnessIcon(val), bg);

			input->update();

			if (input->isActive(SETTINGS) || input->isActive(CONFIRM) || input->isActive(CANCEL)) {
				break;
			} else if (input->isActive(LEFT) || input->isActive(DEC) || input->isActive(SECTION_PREV)) {
				val = setBacklight(stepBacklight(val, -1), false);
			} else if (input->isActive(RIGHT) || input->isActive(INC) || input->isActive(SECTION_NEXT)) {
				val = setBacklight(stepBacklight(val, 1), false);
			} else if (input->isActive(BACKLIGHT)) {
				SDL_Delay(80);
				val = platform->getBacklight();
			}

			val = constrain(val, 1, 100);
		}

		bg->blit(s, 0, 0);
		s->flip();
		delete bg;

		powerManager->resetSuspendTimer();
		confInt["backlight"] = val;
	}

	platform->setBacklight(val);

	return val;
}

int GMenu2X::drawButton(Button *btn, int x, int y) {
	if (y < 0) y = platform->h + y;
	btn->setPosition(x, y);
	return btn->paint();
}

int GMenu2X::drawButton(Surface *s, const string &btn, const string &text, int x, int y) {
	if (y < 0) y = platform->h + y;
	Surface *icon = sc["skin:imgs/buttons/" + btn + ".png"];
	if (icon != NULL) {
		icon->blit(s, x, y, HAlignLeft | VAlignMiddle);
		x += 19;
		if (!text.empty()) {
			s->write(font, text, x, y, VAlignMiddle, skinConfColor["fontAlt"], skinConfColor["fontAltOutline"]);
			x += font->getTextWidth(text);
		}
	}
	return x + 6;
}

int GMenu2X::drawButtonRight(Surface *s, const string &btn, const string &text, int x, int y) {
	if (y < 0) y = platform->h + y;
	Surface *icon = sc["skin:imgs/buttons/" + btn + ".png"];
	if (icon != NULL) {
		if (!text.empty()) {
			x -= font->getTextWidth(text);
			s->write(font, text, x, y, HAlignLeft | VAlignMiddle, skinConfColor["fontAlt"], skinConfColor["fontAltOutline"]);
		}
		x -= 19;
		icon->blit(s, x, y, HAlignLeft | VAlignMiddle);
	}
	return x - 6;
}

void GMenu2X::drawScrollBar(uint32_t pagesize, uint32_t totalsize, uint32_t pagepos, SDL_Rect scrollRect, const uint8_t align) {
	if (totalsize <= pagesize) return;
	SDL_Rect bar = {2, 2, 2, 2};

	if ((align & VAlignBottom) || (align & VAlignTop)) {
		bar.w = (scrollRect.w - 3) * pagesize / totalsize;
		bar.x = (scrollRect.w - 3) * pagepos / totalsize;
		bar.x = scrollRect.x + bar.x + 3;

		if (align & VAlignTop) {
			bar.y = scrollRect.y + 2; // top
		} else {
			bar.y = scrollRect.y + scrollRect.h - 4; // bottom
		}

		if (bar.w < 8) {
			bar.w = 8;
		}

		if (bar.x + bar.w > scrollRect.x + scrollRect.w - 3) {
			bar.x = scrollRect.x + scrollRect.w - bar.w - 3;
		}
	} else { // HAlignLeft || HAlignRight
		bar.h = (scrollRect.h - 3) * pagesize / totalsize;
		bar.y = (scrollRect.h - 3) * pagepos / totalsize;
		bar.y = scrollRect.y + bar.y + 3;

		if (align & HAlignRight) {
			bar.x = scrollRect.x + scrollRect.w - 4; // right
		}

		if (bar.h < 8) {
			bar.h = 8;
		}

		if (bar.y + bar.h > scrollRect.y + scrollRect.h - 3) {
			bar.y = scrollRect.y + scrollRect.h - bar.h - 3;
		}
	}

	s->box(bar, skinConfColor["selectionBg"]);
	s->rectangle(bar.x - 1, bar.y - 1, bar.w + 2, bar.h + 2, skinConfColor["listBg"]);
}

void GMenu2X::drawSlider(int val, int min, int max, string icon, Surface *bg) {
	SDL_Rect progress = {52, 32, platform->w - 84, 8};
	SDL_Rect box = {20, 20, platform->w - 40, 32};

	val = constrain(val, min, max);

	bg->blit(s,0,0);
	s->box(box, skinConfColor["messageBoxBg"]);
	s->rectangle(box.x + 2, box.y + 2, box.w - 4, box.h - 4, skinConfColor["messageBoxBorder"]);

	sc[icon]->blit(s, 28, 28);

	s->box(progress, skinConfColor["messageBoxBg"]);
	s->box(progress.x + 1, progress.y + 1, val * (progress.w - 3) / max + 1, progress.h - 2, skinConfColor["messageBoxSelection"]);
	s->flip();
}

uint32_t GMenu2X::timerFlip(uint32_t interval, void *param) {
	instance->s->flip();
	return 0;
};
