/*
 * PG0 library
 *
 * screen_sound.c
 *
 * Square wave synthesizer (playSound / playMusic / bgm) on a waveOut mixer thread.
 */

/* Include Files */
#include <windows.h>
#include <mmsystem.h>
#include <tchar.h>
#include <stdlib.h>
#include <math.h>
#include <float.h>

#include "screen.h"

#pragma comment(lib, "winmm.lib")

/* Define */
#define SND_RATE				44100
#define SND_FRAMES				256
#define SND_BUFFERS				6
#define SND_GAIN				0.5
/* tracks alive at a time and the notes they hold together; a track over them is not queued */
#define SND_TRACKS_MAX			1024
#define SND_NOTES_TOTAL			100000
/* notes that sound at the same time in a track and in all tracks; the rest is silent */
#define SND_TRACK_VOICES		32
#define SND_VOICES				64
/* the longest start and length of a note (ms) */
#define SND_TIME_MAX			3600000.0
/* the shortest loop of a repeated track (ms) */
#define SND_LOOP_MIN			10.0
/* the mixer thread is given this long to end (ms) */
#define SND_END_WAIT			3000

/* Struct */
typedef struct _SND_TRACK {
	/* the notes that can be heard, in the order they start */
	SC_NOTE *notes;
	int count;
	double loop_len;
	BOOL repeat;
	int group;
	__int64 start;
	/* where the mixer is: the loop, the next note to start and the notes that sound */
	double loop;
	int next;
	int voice[SND_TRACK_VOICES];
	int voices;
	struct _SND_TRACK *next_track;
} SND_TRACK;

/* Global Variables */
static CRITICAL_SECTION snd_cs;
static BOOL snd_cs_init = FALSE;
static volatile BOOL snd_failed = FALSE;
static HANDLE snd_thread = NULL;
static HANDLE snd_event = NULL;
static volatile LONG snd_quit = 0;
static SND_TRACK *snd_tracks = NULL;
static int snd_track_count = 0;
static int snd_note_count = 0;
static __int64 snd_pos = 0;
static HWAVEOUT snd_out = NULL;
static WAVEHDR snd_hdr[SND_BUFFERS];
static short snd_buf[SND_BUFFERS][SND_FRAMES];

/* Local Function Prototypes */

/*
 * snd_lock / snd_unlock
 */
static void snd_lock(void)
{
	if (!snd_cs_init) {
		InitializeCriticalSection(&snd_cs);
		snd_cs_init = TRUE;
	}
	EnterCriticalSection(&snd_cs);
}

static void snd_unlock(void)
{
	LeaveCriticalSection(&snd_cs);
}

/*
 * free_track
 */
static void free_track(SND_TRACK *track)
{
	if (track->notes != NULL) {
		HeapFree(GetProcessHeap(), 0, track->notes);
	}
	HeapFree(GetProcessHeap(), 0, track);
}

/*
 * remove_track - take a track out of the list and free it (prev: the track before it, with the lock held)
 */
static void remove_track(SND_TRACK *track, SND_TRACK *prev)
{
	if (prev == NULL) {
		snd_tracks = track->next_track;
	} else {
		prev->next_track = track->next_track;
	}
	snd_track_count--;
	snd_note_count -= track->count;
	free_track(track);
}

/*
 * track_seek - move a track to a time (ms since it started): the notes that have started by then
 *              become voices, and a repeated track starts over with each loop
 *              (returns the time in the loop)
 */
static double track_seek(SND_TRACK *track, double t)
{
	if (track->repeat) {
		double loop = floor(t / track->loop_len);
		if (loop != track->loop) {
			track->loop = loop;
			track->next = 0;
			track->voices = 0;
		}
		t -= loop * track->loop_len;
	}
	while (track->next < track->count && track->notes[track->next].start <= t) {
		if (track->voices < SND_TRACK_VOICES) {
			track->voice[track->voices++] = track->next;
		}
		track->next++;
	}
	return t;
}

/*
 * mix_track - add one buffer of a track (left: the voices the buffer can still take)
 *             The work depends on the notes that sound and that start, not on the notes of the track.
 */
static void mix_track(SND_TRACK *track, double *mix, int *left)
{
	const __int64 pos = snd_pos - track->start;
	double first = (double)pos * 1000.0 / SND_RATE;
	double last = (double)(pos + SND_FRAMES - 1) * 1000.0 / SND_RATE;
	double t, local, phase;
	BOOL same = TRUE;
	int i, k, used = 0;

	if (track->repeat) {
		same = (floor(first / track->loop_len) == track->loop && floor(last / track->loop_len) == track->loop);
		last -= track->loop * track->loop_len;
	}
	if (same && track->voices == 0 && (track->next >= track->count || track->notes[track->next].start > last)) {
		/* nothing sounds or starts in this buffer */
		return;
	}
	/* without a voice left the track only moves to the end of the buffer */
	for (i = (*left > 0) ? 0 : SND_FRAMES - 1; i < SND_FRAMES; i++) {
		t = track_seek(track, (double)(pos + i) * 1000.0 / SND_RATE);
		for (k = 0; k < track->voices; ) {
			const SC_NOTE *note = &track->notes[track->voice[k]];
			local = t - note->start;
			if (local >= note->len) {
				track->voice[k] = track->voice[--track->voices];
				continue;
			}
			if (k < *left) {
				phase = local / 1000.0 * note->freq;
				phase -= floor(phase);
				mix[i] += ((phase < 0.5) ? 1.0 : -1.0) * note->vol * SND_GAIN;
			}
			k++;
		}
		if (track->voices > used) {
			used = track->voices;
		}
	}
	*left = (used < *left) ? *left - used : 0;
}

/*
 * fill_buffer - mix the active tracks into one buffer
 */
static void fill_buffer(short *buf)
{
	SND_TRACK *track, *prev, *next;
	double mix[SND_FRAMES];
	int left = SND_VOICES;
	int i;

	ZeroMemory(mix, sizeof(mix));
	snd_lock();
	prev = NULL;
	for (track = snd_tracks; track != NULL; track = next) {
		next = track->next_track;
		mix_track(track, mix, &left);
		/* drop the tracks that have finished */
		if (!track->repeat && (double)(snd_pos + SND_FRAMES - track->start) * 1000.0 / SND_RATE >= track->loop_len) {
			remove_track(track, prev);
			continue;
		}
		prev = track;
	}
	snd_pos += SND_FRAMES;
	snd_unlock();
	for (i = 0; i < SND_FRAMES; i++) {
		double v = mix[i];
		if (v > 1.0) v = 1.0;
		if (v < -1.0) v = -1.0;
		buf[i] = (short)(v * 32767.0);
	}
}

/*
 * sound_thread - keep the waveOut device fed
 */
static DWORD WINAPI sound_thread(LPVOID param)
{
	WAVEFORMATEX fmt;
	int i;

	ZeroMemory(&fmt, sizeof(fmt));
	fmt.wFormatTag = WAVE_FORMAT_PCM;
	fmt.nChannels = 1;
	fmt.nSamplesPerSec = SND_RATE;
	fmt.wBitsPerSample = 16;
	fmt.nBlockAlign = fmt.nChannels * fmt.wBitsPerSample / 8;
	fmt.nAvgBytesPerSec = fmt.nSamplesPerSec * fmt.nBlockAlign;
	if (waveOutOpen(&snd_out, WAVE_MAPPER, &fmt, (DWORD_PTR)snd_event, 0, CALLBACK_EVENT) != MMSYSERR_NOERROR) {
		/* no output device: sc_sound_play() stops queueing tracks nobody would consume */
		snd_out = NULL;
		snd_failed = TRUE;
		return 0;
	}
	ZeroMemory(snd_hdr, sizeof(snd_hdr));
	for (i = 0; i < SND_BUFFERS; i++) {
		snd_hdr[i].lpData = (LPSTR)snd_buf[i];
		snd_hdr[i].dwBufferLength = sizeof(snd_buf[i]);
		waveOutPrepareHeader(snd_out, &snd_hdr[i], sizeof(WAVEHDR));
		fill_buffer(snd_buf[i]);
		waveOutWrite(snd_out, &snd_hdr[i], sizeof(WAVEHDR));
	}
	while (!snd_quit) {
		WaitForSingleObject(snd_event, 100);
		for (i = 0; i < SND_BUFFERS && !snd_quit; i++) {
			if (snd_hdr[i].dwFlags & WHDR_DONE) {
				fill_buffer(snd_buf[i]);
				waveOutWrite(snd_out, &snd_hdr[i], sizeof(WAVEHDR));
			}
		}
	}
	waveOutReset(snd_out);
	for (i = 0; i < SND_BUFFERS; i++) {
		waveOutUnprepareHeader(snd_out, &snd_hdr[i], sizeof(WAVEHDR));
	}
	waveOutClose(snd_out);
	snd_out = NULL;
	return 0;
}

/*
 * sound_start - start the mixer thread
 */
static BOOL sound_start(void)
{
	if (snd_thread != NULL) {
		return !snd_failed;
	}
	/* the critical section must exist before the mixer thread can race for it */
	if (!snd_cs_init) {
		InitializeCriticalSection(&snd_cs);
		snd_cs_init = TRUE;
	}
	snd_quit = 0;
	snd_pos = 0;
	snd_failed = FALSE;
	snd_event = CreateEvent(NULL, FALSE, FALSE, NULL);
	if (snd_event == NULL) {
		return FALSE;
	}
	snd_thread = CreateThread(NULL, 0, sound_thread, NULL, 0, NULL);
	if (snd_thread == NULL) {
		CloseHandle(snd_event);
		snd_event = NULL;
		return FALSE;
	}
	SetThreadPriority(snd_thread, THREAD_PRIORITY_HIGHEST);
	return TRUE;
}

/*
 * compare_notes - order of the notes of a track: by the time they start
 */
static int compare_notes(const void *a, const void *b)
{
	const double sa = ((const SC_NOTE *)a)->start;
	const double sb = ((const SC_NOTE *)b)->start;

	return (sa < sb) ? -1 : ((sa > sb) ? 1 : 0);
}

/*
 * sc_sound_play - queue a sequence of notes (SC_SOUND_NOTES_MAX at most, the rest is not played)
 */
BOOL sc_sound_play(const SC_NOTE *notes, int count, BOOL repeat, int group)
{
	SND_TRACK *track;
	SC_NOTE note;
	double end = 0;
	int i, n = 0;

	if (notes == NULL || count <= 0) {
		return FALSE;
	}
	if (count > SC_SOUND_NOTES_MAX) {
		count = SC_SOUND_NOTES_MAX;
	}
	if (!sound_start()) {
		return FALSE;
	}
	track = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(SND_TRACK));
	if (track == NULL) {
		return FALSE;
	}
	track->notes = HeapAlloc(GetProcessHeap(), 0, sizeof(SC_NOTE) * count);
	if (track->notes == NULL) {
		HeapFree(GetProcessHeap(), 0, track);
		return FALSE;
	}
	track->repeat = repeat;
	track->group = group;
	track->loop_len = 0;
	for (i = 0; i < count; i++) {
		note = notes[i];
		/* times are numbers within SND_TIME_MAX */
		if (_isnan(note.start) || _isnan(note.len)) {
			note.start = 0;
			note.len = 0;
		}
		if (note.start > SND_TIME_MAX) note.start = SND_TIME_MAX;
		if (note.start < -SND_TIME_MAX) note.start = -SND_TIME_MAX;
		if (note.len > SND_TIME_MAX) note.len = SND_TIME_MAX;
		end = note.start + note.len;
		if (end > track->loop_len) {
			track->loop_len = end;
		}
		/* only what can be heard is kept */
		if (note.len > 0 && note.freq > 0 && note.freq < SND_RATE && _finite(note.vol) && note.vol != 0) {
			track->notes[n++] = note;
		}
	}
	if (repeat) {
		/* the web version restarts when the last note of the list ends */
		track->loop_len = (end > SND_LOOP_MIN) ? end : SND_LOOP_MIN;
		if (!(end > 0)) {
			n = 0;
		}
	}
	if (n == 0) {
		/* silence */
		free_track(track);
		return TRUE;
	}
	qsort(track->notes, n, sizeof(SC_NOTE), compare_notes);
	track->count = n;
	snd_lock();
	if (snd_track_count >= SND_TRACKS_MAX || snd_note_count + n > SND_NOTES_TOTAL) {
		snd_unlock();
		free_track(track);
		return FALSE;
	}
	track->start = snd_pos;
	track->next_track = snd_tracks;
	snd_tracks = track;
	snd_track_count++;
	snd_note_count += n;
	snd_unlock();
	return TRUE;
}

/*
 * sc_sound_stop - stop the tracks of a group (SOUND_GROUP_ALL: every track)
 */
void sc_sound_stop(int group)
{
	SND_TRACK *track, *prev = NULL, *next;

	if (snd_thread == NULL) {
		return;
	}
	snd_lock();
	for (track = snd_tracks; track != NULL; track = next) {
		next = track->next_track;
		if (group == SOUND_GROUP_ALL || track->group == group) {
			remove_track(track, prev);
			continue;
		}
		prev = track;
	}
	snd_unlock();
}

/*
 * sc_sound_shutdown - stop the mixer thread
 */
void sc_sound_shutdown(void)
{
	BOOL ended;

	if (snd_thread == NULL) {
		return;
	}
	InterlockedExchange(&snd_quit, 1);
	SetEvent(snd_event);
	ended = (WaitForSingleObject(snd_thread, SND_END_WAIT) != WAIT_TIMEOUT);
	if (!ended) {
		TerminateThread(snd_thread, 0);
	}
	CloseHandle(snd_thread);
	snd_thread = NULL;
	CloseHandle(snd_event);
	snd_event = NULL;
	if (!ended) {
		/* a thread stuck in the device may own the lock: the lock, the tracks and the device are left as they are */
		snd_cs_init = FALSE;
		snd_tracks = NULL;
		snd_track_count = 0;
		snd_note_count = 0;
		snd_out = NULL;
		return;
	}
	snd_lock();
	while (snd_tracks != NULL) {
		remove_track(snd_tracks, NULL);
	}
	snd_unlock();
}
/* End of source */
