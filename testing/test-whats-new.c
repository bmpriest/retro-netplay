/* Onboarding by release: a first run shows every page but the upgrade ones;
 * someone who finished an older onboarding sees only the pages newer than
 * the release its marker records ("What's new"), and nothing when there are
 * none. The pak's own pak_onboarding.json must load. */
#include "../app/onboarding.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static NS_Settings settings;
NS_Settings* NS_settings(void) { return &settings; }

static char path[] = "/tmp/netplay-whats-new-XXXXXX";
static void write_file(const char* p, const char* text) {
	FILE* f = fopen(p, "w");
	assert(f);
	fputs(text, f);
	fclose(f);
}

static const char* PAGES =
	"{\"pages\":["
	"{\"title\":\"Welcome\"},"
	"{\"title\":\"New in 1.2\",\"since\":\"v1.2.0\",\"upgrade\":true},"
	"{\"title\":\"Internet\",\"since\":\"v1.2.0\"},"
	"{\"title\":\"Later\",\"since\":\"v1.10.0\"},"
	"{\"title\":\"Ready\"}]}";

static void titles(char* out, size_t n) {
	out[0] = '\0';
	for (int i = 0; i < OB_count(); i++) {
		strncat(out, OB_page(i)->title, n - strlen(out) - 1);
		if (i + 1 < OB_count()) strncat(out, "|", n - strlen(out) - 1);
	}
}

int main(int argc, char** argv) {
	char got[256];
	assert(OB_versionCompare("v1.10.0", "v1.2.0") > 0 && OB_versionCompare("v1.2.0", "") > 0 &&
	       OB_versionCompare("", "") == 0 && OB_versionCompare("1", "v0.0.1") < 0);
	printf("PASS releases compare by number (v1.10.0 after v1.2.0), and \"\" before all\n");

	int fd = mkstemp(path);
	assert(fd >= 0);
	close(fd);
	write_file(path, PAGES);

	assert(OB_load(path) && OB_select(false, "") == 4);
	titles(got, sizeof(got));
	assert(!strcmp(got, "Welcome|Internet|Later|Ready") && !strcmp(OB_newest(), "v1.10.0"));
	printf("PASS a first run: every page but the upgrade one (%s)\n", got);

	assert(OB_load(path) && OB_select(true, "") == 3);
	titles(got, sizeof(got));
	assert(!strcmp(got, "New in 1.2|Internet|Later"));
	printf("PASS after an onboarding from before versions: what's new (%s)\n", got);

	assert(OB_load(path) && OB_select(true, "v1.2.0") == 1);
	titles(got, sizeof(got));
	assert(!strcmp(got, "Later"));
	printf("PASS after v1.2.0's: only what is newer (%s)\n", got);

	assert(OB_load(path) && OB_select(true, "v1.10.0") == 0);
	printf("PASS after the newest: nothing to show\n");

	char marker[] = "/tmp/netplay-whats-new-marker-XXXXXX";
	fd = mkstemp(marker);
	assert(fd >= 0);
	close(fd);
	bool exists;
	char seen[16];
	write_file(marker, "1\n");
	OB_readMarker(marker, &exists, seen, sizeof(seen));
	assert(exists && !strcmp(seen, ""));
	write_file(marker, "v1.2.0\n");
	OB_readMarker(marker, &exists, seen, sizeof(seen));
	assert(exists && !strcmp(seen, "v1.2.0"));
	unlink(marker);
	OB_readMarker(marker, &exists, seen, sizeof(seen));
	assert(!exists && !strcmp(seen, ""));
	printf("PASS the marker: \"1\" from before versions has seen none, a release is kept, none is no marker\n");

	write_file(path, "{\"pages\":[{\"title\":\"Bad\",\"upgrade\":true}]}");
	assert(!OB_load(path));
	write_file(path, "{\"pages\":[{\"title\":\"Bad\",\"since\":\"1.2\"}]}");
	assert(!OB_load(path));
	printf("PASS an upgrade page without a release, or a release not vX.Y.Z, is refused\n");
	unlink(path);

	if (argc > 1) {
		assert(OB_load(argv[1]));
		int all = OB_count();
		OB_select(false, "");
		int first = OB_count();
		assert(OB_load(argv[1]));
		OB_select(true, "");
		printf("PASS the pak's pak_onboarding.json loads: %d pages, %d on a first run, %d as what's new from v1.1.0 (newest %s)\n",
		       all, first, OB_count(), OB_newest());
	}
	return 0;
}
