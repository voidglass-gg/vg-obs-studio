#include <obs-audio-sample-clock.h>
#include <stdio.h>

int main(void)
{
	struct obs_pcm_clock pcm = {0};
	uint64_t ns;
	for (int64_t block = 0; block < 32; ++block)
		obs_pcm_observe(&pcm, block * 1024, 1024, 1000000000 + block * 25000000);
	if (obs_pcm_prove(&pcm, 48, 48000, &ns) != OBS_PROOF_PRESENT || ns != 1001000000)
		return 1;
	obs_pcm_observe(&pcm, 32 * 1024, 1024, 1800000000);
	if (obs_pcm_prove(&pcm, 48, 48000, &ns) != OBS_PROOF_NO_RETAINED_BLOCK || ns ||
	    obs_pcm_prove(&pcm, -1024, 48000, &ns) != OBS_PROOF_NEGATIVE_SAMPLE || ns)
		return 2;
	obs_pcm_observe(&pcm, 32 * 1024, 1024, 1900000000);
	if (obs_pcm_prove(&pcm, 32 * 1024, 48000, &ns) != OBS_PROOF_AMBIGUOUS || ns)
		return 3;
	obs_pcm_observe(&pcm, 33 * 1024, 1024, 0);
	if (obs_pcm_prove(&pcm, 33 * 1024, 48000, &ns) != OBS_PROOF_UNOBSERVED || ns)
		return 4;
	puts("VGQ1 PCM: present at 32 blocks, evicted at 33, negative priming, overlap and absent origin verified");
	return 0;
}
