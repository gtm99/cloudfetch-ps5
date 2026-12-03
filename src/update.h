#ifndef CF_UPDATE_H
#define CF_UPDATE_H

/* Self-update from the GitHub releases of UPDATE_REPO.
 * A release carries cloudfetch.elf and PPSA99595.zip (the home-screen app). Updating:
 * download + verify (sha256 from the release), refresh the app folder if it is installed, keep a
 * copy in /data/cloudfetch and in the OnionHEN payloads folder if one is there, then send the new
 * ELF to elfldr, which replaces this process (the queue carries over). */
#define UPDATE_REPO "gtm99/cloudfetch-ps5"

void update_start(void);           /* background thread: checks daily when auto_update is on */
char *update_status_json(void);    /* caller frees */
int update_request_check(void);    /* async */
int update_request_apply(void);    /* async; applies even when downloads are running */
int version_compare(const char *a, const char *b); /* "v1.2.10" vs "1.2.9" -> >0 */

#endif
