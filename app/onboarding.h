#ifndef NETPLAY_ONBOARDING_H
#define NETPLAY_ONBOARDING_H

#include <stdbool.h>
#include "netsetup.h"

#define OB_MAX_PAGES 24
#define OB_MAX_OPTIONS 6

typedef struct { char label[48]; int value; } OB_Option;
typedef struct {
	char title[80], description[768], image[256], setting[48];
	OB_Option options[OB_MAX_OPTIONS];
	int option_count;
	char since[16];   /* "v1.2.0": the release the page is new in; "" since the start */
	bool upgrade;     /* only for someone who finished an older onboarding ("What's new") */
} OB_Page;

bool OB_load(const char* path);
/* The onboarding-complete marker's content: the newest `since` the user has
 * seen, or "" for none (a marker from before versions, or none at all). */
void OB_readMarker(const char* path, bool* exists, char* seen, size_t seen_len);
/* Keep the pages this run shows: everything but the upgrade pages for a
 * first run (!done); only pages newer than `seen` for someone who finished
 * before. Returns how many are left (0: nothing new to show). */
int OB_select(bool done, const char* seen);
/* The newest `since` of all pages loaded (before OB_select), for the marker. */
const char* OB_newest(void);
/* -1, 0, 1 as release a is older than, equal to, newer than b ("" oldest). */
int OB_versionCompare(const char* a, const char* b);
int OB_count(void);
const OB_Page* OB_page(int index);
int OB_settingValue(const char* key, const NS_Settings* settings);
bool OB_apply(const char* key, int value, NS_Settings* settings);

#endif
