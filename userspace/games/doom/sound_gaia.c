#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <gaia/audio.h>

#include "doomgeneric/deh_str.h"
#include "doomgeneric/doomtype.h"
#include "doomgeneric/m_argv.h"
#include "doomgeneric/m_config.h"
#include "doomgeneric/sounds.h"
#include "doomgeneric/w_wad.h"
#include "doomgeneric/z_zone.h"

#define MAX_CHANNELS 32
#define MIX_FRAMES 1024
#define AUDIO_TARGET_BYTES (48 * 1024)

int snd_samplerate      = 44100;
int snd_cachesize       = 64 * 1024 * 1024;
int snd_maxslicetime_ms = 28;

static boolean audio_initialized = false;
static boolean sfx_prefix        = true;

int snd_sfxdevice   = SNDDEVICE_SB;
int snd_musicdevice = SNDDEVICE_NONE;

char *snd_musiccmd = "";

void I_BindSoundVariables(void) {
  M_BindVariable("snd_samplerate", &snd_samplerate);
  M_BindVariable("snd_cachesize", &snd_cachesize);
  M_BindVariable("snd_maxslicetime_ms", &snd_maxslicetime_ms);
  M_BindVariable("snd_sfxdevice", &snd_sfxdevice);
  M_BindVariable("snd_musicdevice", &snd_musicdevice);
  M_BindVariable("snd_musiccmd", &snd_musiccmd);
}

typedef struct {
  uint32_t sample_rate;
  uint32_t length;
  uint8_t samples[];
} SoundData;

typedef struct {
  const SoundData *sound;

  uint64_t position;
  uint64_t step;

  int left;
  int right;

  boolean active;
} SoundChannel;

static SoundChannel channels[MAX_CHANNELS];

static int16_t mix_buffer[MIX_FRAMES * 2];

static size_t pending_offset;
static size_t pending_bytes;

static uint16_t read_le16(const uint8_t *data) {
  return (uint16_t)data[0] | ((uint16_t)data[1] << 8);
}

static uint32_t read_le32(const uint8_t *data) {
  return (uint32_t)data[0] | ((uint32_t)data[1] << 8) | ((uint32_t)data[2] << 16) |
         ((uint32_t)data[3] << 24);
}

static SoundData *cache_sound(sfxinfo_t *sfx) {
  if (sfx->link)
    sfx = sfx->link;

  if (sfx->driver_data)
    return sfx->driver_data;

  int lump = I_GetSfxLumpNum(sfx);

  if (lump < 0)
    return NULL;

  int lump_length = W_LumpLength(lump);

  if (lump_length < 8)
    return NULL;

  const uint8_t *data = W_CacheLumpNum(lump, PU_STATIC);

  uint16_t format = read_le16(data);
  uint16_t rate   = read_le16(data + 2);
  uint32_t length = read_le32(data + 4);

  if (format != 3 || rate == 0 || length <= 48 || length > (uint32_t)(lump_length - 8)) {
    W_ReleaseLumpNum(lump);
    return NULL;
  }

  // Match the original DMX sample trimming.
  length -= 32;

  SoundData *sound = malloc(sizeof(*sound) + length);

  if (!sound) {
    W_ReleaseLumpNum(lump);
    return NULL;
  }

  sound->sample_rate = rate;
  sound->length      = length;

  memcpy(sound->samples, data + 8 + 16, length);

  W_ReleaseLumpNum(lump);

  sfx->driver_data = sound;

  return sound;
}

static boolean valid_channel(int channel) { return channel >= 0 && channel < MAX_CHANNELS; }

static int clamp(int value, int min, int max) {
  if (value < min)
    return min;

  if (value > max)
    return max;

  return value;
}

static void mix_audio(size_t frames) {
  for (size_t frame = 0; frame < frames; frame++) {
    int32_t left  = 0;
    int32_t right = 0;

    for (int i = 0; i < MAX_CHANNELS; i++) {
      SoundChannel *ch = &channels[i];

      if (!ch->active)
        continue;

      uint64_t index = ch->position >> 16;

      if (index >= ch->sound->length) {
        ch->active = false;
        continue;
      }

      // Convert unsigned 8-bit PCM to signed 16-bit PCM.
      int32_t sample = ((int32_t)ch->sound->samples[index] - 128) * 256;

      left += (sample * ch->left) / 255;
      right += (sample * ch->right) / 255;

      ch->position += ch->step;

      if ((ch->position >> 16) >= ch->sound->length)
        ch->active = false;
    }

    // Saturate after mixing to prevent integer wraparound.
    mix_buffer[frame * 2] = (int16_t)clamp(left, -32768, 32767);

    mix_buffer[frame * 2 + 1] = (int16_t)clamp(right, -32768, 32767);
  }
}

void I_InitSound(boolean use_sfx_prefix) {
  if (audio_initialized)
    return;

  if (snd_sfxdevice == SNDDEVICE_NONE || M_CheckParm("-nosound") || M_CheckParm("-nosfx"))
    return;

  sfx_prefix = use_sfx_prefix;

  memset(channels, 0, sizeof(channels));

  pending_offset = 0;
  pending_bytes  = 0;

  long result = audio_open(snd_samplerate, AUDIO_CHANNELS_STEREO, AUDIO_FORMAT_S16_LE);

  if (result != 0) {
    printf("I_InitSound: audio_open failed (%ld)\n", result);
    return;
  }

  audio_initialized = true;

  printf("I_InitSound: %d Hz, stereo, S16_LE\n", snd_samplerate);
}

void I_ShutdownSound(void) {
  if (!audio_initialized)
    return;

  audio_close();

  audio_initialized = false;

  memset(channels, 0, sizeof(channels));

  pending_bytes  = 0;
  pending_offset = 0;

  for (int i = 0; i < NUMSFX; i++) {
    free(S_sfx[i].driver_data);
    S_sfx[i].driver_data = NULL;
  }
}

int I_GetSfxLumpNum(sfxinfo_t *sfxinfo) {
  char name[9];

  if (sfxinfo->link)
    sfxinfo = sfxinfo->link;

  snprintf(name, sizeof(name), sfx_prefix ? "ds%s" : "%s", DEH_String(sfxinfo->name));

  return W_CheckNumForName(name);
}

void I_UpdateSound(void) {
  if (!audio_initialized)
    return;

  struct audio_status status;

  if (audio_status(&status) != 0)
    return;

  size_t queued = (size_t)status.ring_queued + status.device_queued;

  if (queued >= AUDIO_TARGET_BYTES)
    return;

  size_t budget = AUDIO_TARGET_BYTES - queued;

  size_t available = status.ring_capacity - status.ring_queued;

  if (budget > available)
    budget = available;

  budget &= ~(size_t)3;

  while (budget >= 4) {
    if (pending_bytes == 0) {
      size_t frames = budget / 4;

      if (frames > MIX_FRAMES)
        frames = MIX_FRAMES;

      mix_audio(frames);

      pending_offset = 0;
      pending_bytes  = frames * 4;
    }

    size_t count = pending_bytes;

    if (count > budget)
      count = budget;

    const uint8_t *pcm = (const uint8_t *)mix_buffer;

    long written = audio_write(pcm + pending_offset, count);

    if (written <= 0)
      break;

    pending_offset += written;
    pending_bytes -= written;
    budget -= written;
  }
}

void I_UpdateSoundParams(int channel, int vol, int sep) {
  if (!valid_channel(channel))
    return;

  vol = clamp(vol, 0, 127);
  sep = clamp(sep, 0, 255);

  channels[channel].left = clamp(((254 - sep) * vol) / 127, 0, 255);

  channels[channel].right = clamp((sep * vol) / 127, 0, 255);
}

int I_StartSound(sfxinfo_t *sfxinfo, int channel, int vol, int sep) {
  if (!audio_initialized || !valid_channel(channel))
    return -1;

  SoundChannel *ch = &channels[channel];

  ch->active = false;

  SoundData *sound = cache_sound(sfxinfo);

  if (!sound)
    return -1;

  ch->sound    = sound;
  ch->position = 0;

  ch->step = ((uint64_t)sound->sample_rate << 16) / snd_samplerate;

  I_UpdateSoundParams(channel, vol, sep);

  ch->active = true;

  return channel;
}

void I_StopSound(int channel) {
  if (!valid_channel(channel))
    return;

  channels[channel].active = false;
  channels[channel].sound  = NULL;
}

boolean I_SoundIsPlaying(int channel) {
  return audio_initialized && valid_channel(channel) && channels[channel].active;
}

void I_PrecacheSounds(sfxinfo_t *sounds, int num_sounds) {
  if (!audio_initialized)
    return;

  printf("I_PrecacheSounds: caching sound effects\n");

  for (int i = 1; i < num_sounds; i++)
    cache_sound(&sounds[i]);
}
/* --- Music ----------------------------------------------------------- */
void I_InitMusic(void) {}
void I_ShutdownMusic(void) {}
void I_SetMusicVolume(int volume) { (void)volume; }
void I_PauseSong(void) {}
void I_ResumeSong(void) {}
void *I_RegisterSong(void *data, int len) {
  (void)data;
  (void)len;
  return 0;
}
void I_UnRegisterSong(void *handle) { (void)handle; }
void I_PlaySong(void *handle, boolean looping) {
  (void)handle;
  (void)looping;
}
void I_StopSong(void) {}
boolean I_MusicIsPlaying(void) { return 0; }
