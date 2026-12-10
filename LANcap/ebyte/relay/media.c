/* lancap-relay: call media the broker holds back (a taken call; the wallpad's sound before an answer) */
#include "state.h"
#include "media.h"

int media_hold(int pi, const unsigned char *f, size_t len, uint16_t et)
{
	/* a taken call: the caller's voice and video no longer reach the wallpad, the wallpad's no longer reach the caller
	 * (lancap-events sends the panel's voice itself and reads the caller's on the apartment port) */
	if (rs.media_ip && et == 0x0800 && len >= 34 && f[23] == 17) {
		uint32_t s, t;
		memcpy(&s, f + 26, 4);
		memcpy(&t, f + 30, 4);
		if ((s == rs.wp_ip && t == rs.media_ip) || (s == rs.media_ip && t == rs.wp_ip)) {
			cnt.n_media_drop++;
			return 1;
		}
	}
	/* a lobby call the broker is the endpoint of, not answered yet: the wallpad's microphone is live from its automatic
	 * CONNECT on (the real calls: room sounds and its own notification tones reached the station before anyone
	 * answered, user 2026-12-09), so its UDP to the station is not passed on until it is answered on the wallpad. The
	 * station's video and sound still reach the wallpad (its screen shows the visitor). */
	if (cfg.ep_on && et == 0x0800 && len >= 34 && f[23] == 17 && pi == rs.wp_port) {
		uint32_t s, t;
		memcpy(&s, f + 26, 4);
		memcpy(&t, f + 30, 4);
		if (s == rs.wp_ip)
			for (int i = 0; i < MAXCX; i++)
				if (cxs[i].used && cxs[i].fl && cxs[i].fl->cip == t && cxs[i].answer != A_WALLPAD) {
					cnt.n_hush++;
					return 1;
				}
	}
	return 0;
}
