#include <obs-audio-sample-clock.h>
#include <stdio.h>

static int check_provenance(void)
{
	struct obs_pcm_provenance_clock clock = {0};
	struct obs_pcm_fragment fragments[OBS_PCM_MAX_FRAGMENTS];
	const uint64_t pause = 15082476250500;
	const uint64_t resume = 15084476250500;

	/* Fixed source witnesses from Astra's receipt-only pause fixture. */
	obs_pcm_provenance_observe(&clock,
				  &(struct obs_pcm_source_span){.first = 99075,
								.block = 137,
								.raw_ns = 15082460300366,
								.pause_ns = pause,
								.raw_frames = 1024,
								.frames = 765});
	obs_pcm_provenance_observe(&clock,
				  &(struct obs_pcm_source_span){.first = 99840,
								.block = 231,
								.raw_ns = 15084465633700,
								.pause_ns = pause,
								.resume_ns = resume,
								.raw_frames = 1024,
								.retained_offset = 509,
								.frames = 515});
	uint32_t n = obs_pcm_provenance_split(&clock, 99328, 1024, 48000, 1, 48000, fragments);
	if (n != 2 || fragments[0].status != OBS_PROOF_PRESENT || fragments[1].status != OBS_PROOF_PRESENT ||
	    fragments[0].count != 512 || fragments[0].raw_offset != 253 || fragments[0].block != 137 ||
	    fragments[0].native_ns != 15082465571199 || fragments[0].pause_ns != pause ||
	    fragments[1].offset != 512 || fragments[1].count != 512 || fragments[1].raw_offset != 509 ||
	    fragments[1].retained_offset != 509 || fragments[1].block != 231 ||
	    fragments[1].native_ns != 15084476237866 || fragments[1].pause_ns != pause ||
	    fragments[1].resume_ns != resume || resume - fragments[1].native_ns != 12634)
		return 5;

	clock = (struct obs_pcm_provenance_clock){0};
	obs_pcm_provenance_observe(&clock, &(struct obs_pcm_source_span){.block = 1,
									 .raw_ns = 1000000000,
									 .raw_frames = 6,
									 .frames = 6});
	obs_pcm_provenance_observe(&clock, &(struct obs_pcm_source_span){.first = 4,
									 .block = 2,
									 .raw_ns = 1100000000,
									 .raw_frames = 4,
									 .frames = 4});
	obs_pcm_provenance_drop_prefix(&clock, 2);
	n = obs_pcm_provenance_split(&clock, -1, 9, 48000, 1, 48000, fragments);
	if (n != 5 || fragments[0].status != OBS_PROOF_NEGATIVE_SAMPLE || fragments[0].count != 1 ||
	    fragments[1].status != OBS_PROOF_PRESENT || fragments[1].offset != 1 || fragments[1].count != 2 ||
	    fragments[1].retained_offset != 2 || fragments[1].native_ns != 1000041666 ||
	    fragments[2].status != OBS_PROOF_AMBIGUOUS || fragments[2].native_ns || fragments[2].offset != 3 ||
	    fragments[2].count != 2 || fragments[3].status != OBS_PROOF_PRESENT || fragments[3].count != 2 ||
	    fragments[3].raw_offset != 2 || fragments[4].status != OBS_PROOF_NO_RETAINED_BLOCK ||
	    fragments[4].offset != 7 || fragments[4].count != 2)
		return 6;

	n = obs_pcm_provenance_split(&clock, 0, 9, 48000, 2, 48000, fragments);
	if (n != 1 || fragments[0].status != OBS_PROOF_PCM_TIMEBASE || fragments[0].count != 9)
		return 7;

	/* Exercise the exact maximum number of disjoint intervals. */
	clock = (struct obs_pcm_provenance_clock){0};
	for (int64_t block = 0; block < OBS_PCM_RETAINED_BLOCKS; block++)
		obs_pcm_provenance_observe(&clock, &(struct obs_pcm_source_span){.first = 2 * block + 1,
										 .block = block + 1,
										 .raw_ns = 1200000000,
										 .raw_frames = 1,
										 .frames = 1});
	n = obs_pcm_provenance_split(&clock, -1, OBS_PCM_MAX_FRAGMENTS, 48000, 1, 48000, fragments);
	if (n != OBS_PCM_MAX_FRAGMENTS || fragments[n - 1].status != OBS_PROOF_NO_RETAINED_BLOCK ||
	    fragments[n - 1].offset != n - 1 || fragments[n - 1].count != 1)
		return 8;

	/* A delayed encoder may return a range outside the fixed history. */
	clock = (struct obs_pcm_provenance_clock){0};
	for (int64_t block = 0; block < 1000000; block++)
		obs_pcm_provenance_observe(&clock, &(struct obs_pcm_source_span){.first = block * 1024,
										 .block = block + 1,
										 .raw_ns = 1300000000 + block * 25000000,
										 .raw_frames = 1024,
										 .frames = 1024});
	const int64_t retained = (1000000 - OBS_PCM_RETAINED_BLOCKS) * 1024;
	n = obs_pcm_provenance_split(&clock, retained - 512, 2048, 48000, 1, 48000, fragments);
	if (n != 3 || fragments[0].status != OBS_PROOF_NO_RETAINED_BLOCK || fragments[0].count != 512 ||
	    fragments[1].status != OBS_PROOF_PRESENT || fragments[1].offset != 512 || fragments[1].count != 1024 ||
	    fragments[2].status != OBS_PROOF_PRESENT || fragments[2].offset != 1536 || fragments[2].count != 512)
		return 9;

	clock = (struct obs_pcm_provenance_clock){0};
	obs_pcm_provenance_observe(&clock, &(struct obs_pcm_source_span){.first = 1,
									 .block = 1,
									 .raw_frames = 4,
									 .retained_offset = 2,
									 .frames = 2,
									 .pause_ns = pause,
									 .resume_ns = resume});
	n = obs_pcm_provenance_split(&clock, 0, 3, 48000, 1, 48000, fragments);
	if (n != 2 || fragments[0].status != OBS_PROOF_NO_RETAINED_BLOCK || fragments[0].count != 1 ||
	    fragments[1].status != OBS_PROOF_UNOBSERVED || fragments[1].offset != 1 || fragments[1].count != 2 ||
	    fragments[1].block || fragments[1].raw_ns || fragments[1].native_ns || fragments[1].raw_frames ||
	    fragments[1].raw_offset || fragments[1].retained_frames || fragments[1].retained_offset ||
	    fragments[1].pause_ns || fragments[1].resume_ns)
		return 10;
	printf("PCM provenance: pause, real cuts, ambiguity, gaps, startup, absent origin, 1000000 observations (%zu-byte clock)\n",
	       sizeof(clock));
	return 0;
}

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
	return check_provenance();
}
