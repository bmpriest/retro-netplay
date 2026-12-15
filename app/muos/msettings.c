/*
 * libmsettings for Netplay's front end on muOS: the NextUI settings API with
 * nothing behind it.
 *
 * NextUI's own libmsettings is the device's settings host: InitSettings
 * applies NextUI's saved volume, brightness, colour and display calibration to
 * the hardware and runs amixer. On muOS those belong to muOS, so here every
 * setter does nothing and every getter answers NextUI's default, which is all
 * NextUI's common code (api.c) needs to draw and read the pad.
 */
#include <msettings.h>

void InitSettings(void) {}
void QuitSettings(void) {}
int InitializedSettings(void) { return 1; }

int GetBrightness(void) { return SETTINGS_DEFAULT_BRIGHTNESS; }
int GetColortemp(void) { return SETTINGS_DEFAULT_COLORTEMP; }
int GetContrast(void) { return SETTINGS_DEFAULT_CONTRAST; }
int GetSaturation(void) { return SETTINGS_DEFAULT_SATURATION; }
int GetExposure(void) { return SETTINGS_DEFAULT_EXPOSURE; }
int GetVolume(void) { return SETTINGS_DEFAULT_VOLUME; }
int GetDisplayCalEnabled(void) { return 0; }
int GetDisplayCalRedGain(void) { return 100; }
int GetDisplayCalGreenGain(void) { return 100; }
int GetDisplayCalBlueGain(void) { return 100; }
int GetJack(void) { return 0; }
int GetAudioSink(void) { return AUDIO_SINK_DEFAULT; }
int GetHDMI(void) { return 0; }

void SetRawBrightness(int value) { (void)value; }
void SetRawColortemp(int value) { (void)value; }
void SetRawContrast(int value) { (void)value; }
void SetRawSaturation(int value) { (void)value; }
void SetRawExposure(int value) { (void)value; }
void SetRawDisplayCal(int enabled, int red_gain, int green_gain, int blue_gain) {
	(void)enabled; (void)red_gain; (void)green_gain; (void)blue_gain;
}
void SetRawVolume(int value) { (void)value; }
void SetBrightness(int value) { (void)value; }
void SetColortemp(int value) { (void)value; }
void SetContrast(int value) { (void)value; }
void SetSaturation(int value) { (void)value; }
void SetExposure(int value) { (void)value; }
void SetDisplayCalEnabled(int value) { (void)value; }
void SetDisplayCalRedGain(int value) { (void)value; }
void SetDisplayCalGreenGain(int value) { (void)value; }
void SetDisplayCalBlueGain(int value) { (void)value; }
void SetVolume(int value) { (void)value; }
void SetJack(int value) { (void)value; }
void SetAudioSink(int value) { (void)value; }
void SetHDMI(int value) { (void)value; }
