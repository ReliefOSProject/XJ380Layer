// SPDX-License-Identifier: Apache-2.0
#include "guest.h"

#include <alsa/asoundlib.h>
#include <errno.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <time.h>

enum { AUDIO_STREAMS = 64, AUDIO_TRANSFER = 256, AUDIO_MAX_BUFFER = 8192, UNITY = 65536 };
enum { AUDIO_READY = 1, AUDIO_RUNNING, AUDIO_PAUSED, AUDIO_DRAINING, AUDIO_ERROR };
enum { AUDIO_WRITABLE = 1, AUDIO_DRAINED = 4, AUDIO_FAILED = 8, AUDIO_LOST = 16 };

static const uint32_t rates[] = {8000, 11025, 16000, 22050, 32000, 44100, 48000, 96000};

struct audio_desc {
    uint32_t size, version;
    uint64_t device;
    uint32_t direction, format, rate, channels, buffer, wakeup;
    uint64_t reserved[2];
};

struct audio_status {
    uint32_t size, version, state, events;
    uint64_t device;
    uint32_t format, rate, channels, buffer, writable, readable, volume, muted;
    uint64_t submitted, played, dropped, pending, underruns, latency, timestamp, accuracy;
    uint32_t position, reserved;
};

struct audio_device {
    uint32_t size, version;
    uint64_t id;
    uint32_t directions, format, rate, channels, period, hardware_buffer, max_streams, max_buffer;
    uint32_t count, rates[8], reserved;
    char name[64];
};

struct audio_settings {
    uint32_t size, version, volume, muted;
    uint64_t device, reserved;
};

struct audio_stream {
    snd_pcm_t *pcm;
    uint64_t id;
    struct audio_status status;
    unsigned wakeup;
    bool drained;
};

struct audio {
    struct audio_stream streams[AUDIO_STREAMS];
    uint64_t serial;
    uint32_t volume, muted;
};

static uint64_t audio_time(void)
{
    struct timespec now = {0};
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000000000 + now.tv_nsec;
}

static int open_pcm(snd_pcm_t **pcm)
{
    const char *device = getenv("XJ380_AUDIO_DEVICE");
    return snd_pcm_open(pcm, device && *device ? device : "default", SND_PCM_STREAM_PLAYBACK,
                        SND_PCM_NONBLOCK);
}

static int audio_header(struct guest *guest, uint64_t address, size_t size)
{
    uint32_t header[2];
    int error = guest_read(guest, header, address, sizeof(header));
    if (error)
        return error;
    return header[0] < size || header[1] != 1 ? -EINVAL : 0;
}

static bool valid_rate(uint32_t rate)
{
    for (size_t i = 0; i < sizeof(rates) / sizeof(*rates); i++)
        if (rates[i] == rate)
            return true;
    return false;
}

static int configure_pcm(snd_pcm_t *pcm, struct audio_status *status)
{
    unsigned latency = (uint64_t)status->buffer * 1000000 / status->rate;
    int error = snd_pcm_set_params(pcm, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED,
                                  status->channels, status->rate, 1, latency);
    snd_pcm_uframes_t buffer, period;
    if (!error)
        error = snd_pcm_get_params(pcm, &buffer, &period);
    snd_pcm_sw_params_t *params;
    snd_pcm_sw_params_alloca(&params);
    if (!error)
        error = snd_pcm_sw_params_current(pcm, params);
    snd_pcm_uframes_t boundary;
    if (!error)
        error = snd_pcm_sw_params_get_boundary(params, &boundary);
    if (!error)
        error = snd_pcm_sw_params_set_start_threshold(pcm, params, boundary);
    if (!error)
        error = snd_pcm_sw_params(pcm, params);
    if (!error && buffer < status->buffer)
        status->buffer = buffer;
    return error;
}

static int open_stream(struct guest *guest, uint64_t source, uint64_t target)
{
    struct audio_desc desc;
    int error = guest_read(guest, &desc, source, sizeof(desc));
    if (error)
        return error;
    unsigned buffer = desc.buffer ? desc.buffer : 2048;
    unsigned wakeup = desc.wakeup ? desc.wakeup : 1;
    if (desc.size < sizeof(desc) || desc.version != 1 || desc.device > 1 || desc.format != 1 ||
        !valid_rate(desc.rate) || !desc.channels || desc.channels > 2 || buffer > AUDIO_MAX_BUFFER ||
        wakeup > buffer || desc.reserved[0] || desc.reserved[1])
        return -EINVAL;
    if (desc.direction != 1)
        return desc.direction == 2 ? -EOPNOTSUPP : -EINVAL;
    error = guest_check(guest, target, sizeof(uint64_t), PROT_WRITE);
    if (error)
        return error;

    if (!guest->audio) {
        guest->audio = calloc(1, sizeof(*guest->audio));
        if (!guest->audio)
            return -ENOMEM;
        guest->audio->volume = UNITY;
    }
    struct audio *audio = guest->audio;
    size_t index = 0;
    while (index < AUDIO_STREAMS && audio->streams[index].pcm)
        index++;
    if (index == AUDIO_STREAMS)
        return -ENOSPC;

    struct audio_stream stream = {
        .id = ++audio->serial, .wakeup = wakeup,
        .status = {.size = sizeof(stream.status), .version = 1, .state = AUDIO_READY,
            .device = 1, .format = 1, .rate = desc.rate, .channels = desc.channels,
            .buffer = buffer, .volume = UNITY, .position = 1},
    };
    error = open_pcm(&stream.pcm);
    if (error)
        return error;
    error = configure_pcm(stream.pcm, &stream.status);
    if (!error && stream.wakeup > stream.status.buffer)
        error = -EINVAL;
    if (!error)
        error = guest_write(guest, target, &stream.id, sizeof(stream.id));
    if (error) {
        snd_pcm_close(stream.pcm);
        return error;
    }
    audio->streams[index] = stream;
    return 0;
}

static void audio_status(struct audio_stream *stream)
{
    struct audio_status *status = &stream->status;
    snd_pcm_state_t state = snd_pcm_state(stream->pcm);
    uint64_t outstanding = status->submitted - status->played - status->dropped;
    status->timestamp = audio_time();
    status->events = stream->drained ? AUDIO_DRAINED : 0;
    status->writable = 0;
    if (state == SND_PCM_STATE_DISCONNECTED || status->state == AUDIO_ERROR) {
        status->events |= AUDIO_FAILED | (state == SND_PCM_STATE_DISCONNECTED ? AUDIO_LOST : 0);
        status->state = AUDIO_ERROR;
        return;
    }
    if (state == SND_PCM_STATE_XRUN) {
        status->underruns++;
        // An underrun follows consumption of all queued playback samples.
        status->played += outstanding;
        outstanding = 0;
        if (snd_pcm_prepare(stream->pcm) < 0) {
            status->state = AUDIO_ERROR;
            status->events |= AUDIO_FAILED;
            return;
        }
    } else if (state == SND_PCM_STATE_SETUP && status->state == AUDIO_DRAINING) {
        stream->drained = true;
        status->played += outstanding;
        outstanding = 0;
        status->state = AUDIO_READY;
        status->events = AUDIO_DRAINED;
        if (snd_pcm_prepare(stream->pcm) < 0) {
            status->state = AUDIO_ERROR;
            status->events |= AUDIO_FAILED;
            return;
        }
    } else if (outstanding) {
        snd_pcm_sframes_t delay;
        if (snd_pcm_delay(stream->pcm, &delay) == 0) {
            uint64_t pending = delay > 0 ? (uint64_t)delay : 0;
            if (pending < outstanding) {
                status->played += outstanding - pending;
                outstanding = pending;
            }
        }
    }
    if (status->state == AUDIO_READY || status->state == AUDIO_RUNNING) {
        snd_pcm_sframes_t available = snd_pcm_avail_update(stream->pcm);
        status->writable = outstanding < status->buffer ? status->buffer - outstanding : 0;
        if (available < 0)
            status->writable = 0;
        else if ((uint64_t)available < status->writable)
            status->writable = available;
        if (status->writable >= stream->wakeup)
            status->events |= AUDIO_WRITABLE;
    }
    status->pending = outstanding;
    status->latency = outstanding * 1000000000 / status->rate;
    status->accuracy = 1000000000 / status->rate;
}

static int audio_wait(struct audio_stream *stream, unsigned mask, int32_t timeout)
{
    uint64_t deadline = timeout > 0 ? audio_time() + (uint64_t)timeout * 1000000 : 0;
    if (timeout < -1 || !mask || (mask & ~31U))
        return -EINVAL;
    do {
        audio_status(stream);
        if (stream->status.events & mask)
            return stream->status.events & mask;
        if (stream->status.state == AUDIO_ERROR)
            return -EIO;
        if (!timeout)
            return -EAGAIN;
        if (deadline && audio_time() >= deadline)
            return -ETIMEDOUT;
        struct timespec delay = {0, 1000000};
        if (nanosleep(&delay, NULL) < 0 && errno == EINTR)
            return -EINTR;
    } while (true);
}

static int write_frames(struct guest *guest, struct audio_stream *stream, const uint64_t args[6])
{
    uint32_t frames = args[3] < AUDIO_TRANSFER ? args[3] : AUDIO_TRANSFER;
    if (!frames)
        return 0;
    int error = audio_wait(stream, AUDIO_WRITABLE, (int32_t)args[4]);
    if (error < 0)
        return error;
    if (frames > stream->status.writable)
        frames = stream->status.writable;
    size_t count = frames * stream->status.channels;
    int16_t samples[2 * AUDIO_TRANSFER];
    error = guest_read(guest, samples, args[2], count * sizeof(samples[0]));
    if (error)
        return error;
    uint32_t gain = stream->status.muted || guest->audio->muted ? 0 :
        (uint64_t)stream->status.volume * guest->audio->volume / UNITY;
    for (size_t i = 0; i < count; i++)
        samples[i] = (int32_t)samples[i] * (int32_t)gain / (int32_t)UNITY;
    snd_pcm_sframes_t written = snd_pcm_writei(stream->pcm, samples, frames);
    if (written <= 0)
        return written ? (int)written : -EAGAIN;
    stream->status.submitted += written;
    stream->drained = false;
    if (stream->status.state == AUDIO_RUNNING && snd_pcm_state(stream->pcm) == SND_PCM_STATE_PREPARED) {
        error = snd_pcm_start(stream->pcm);
        if (error)
            stream->status.state = AUDIO_ERROR;
    }
    return written;
}

static int control(struct audio_stream *stream, uint64_t command)
{
    audio_status(stream);
    struct audio_status *status = &stream->status;
    snd_pcm_t *pcm = stream->pcm;
    int error = 0;
    switch (command) {
    case 1: case 3:
        if (status->state == AUDIO_READY) {
            if (status->pending)
                error = snd_pcm_start(pcm);
        } else if (command == 3 && status->state == AUDIO_PAUSED) {
            if (snd_pcm_state(pcm) == SND_PCM_STATE_PAUSED)
                error = snd_pcm_pause(pcm, 0);
        } else {
            return -EINVAL;
        }
        if (!error) {
            status->state = AUDIO_RUNNING;
            stream->drained = false;
        }
        return error;
    case 2:
        if (status->state != AUDIO_RUNNING)
            return -EINVAL;
        if (snd_pcm_state(pcm) != SND_PCM_STATE_PREPARED)
            error = snd_pcm_pause(pcm, 1);
        if (!error)
            status->state = AUDIO_PAUSED;
        return error;
    case 4:
        error = snd_pcm_drop(pcm);
        if (!error)
            error = snd_pcm_prepare(pcm);
        if (!error) {
            status->dropped += status->pending;
            status->state = AUDIO_READY;
            stream->drained = false;
        }
        return error;
    case 5:
        if (status->state == AUDIO_ERROR)
            return -EIO;
        if (status->state == AUDIO_PAUSED && snd_pcm_state(pcm) == SND_PCM_STATE_PAUSED) {
            error = snd_pcm_pause(pcm, 0);
            if (error)
                return error;
        }
        error = snd_pcm_drain(pcm);
        if (error && error != -EAGAIN)
            return error;
        status->state = AUDIO_DRAINING;
        audio_status(stream);
        return 0;
    default:
        return -EINVAL;
    }
}

bool audio_active(const struct guest *guest)
{
    if (guest->audio)
        for (size_t i = 0; i < AUDIO_STREAMS; i++)
            if (guest->audio->streams[i].pcm)
                return true;
    return false;
}

void audio_close(struct guest *guest)
{
    if (!guest->audio)
        return;
    for (size_t i = 0; i < AUDIO_STREAMS; i++) {
        snd_pcm_t *pcm = guest->audio->streams[i].pcm;
        if (pcm)
            snd_pcm_close(pcm);
    }
    free(guest->audio);
    guest->audio = NULL;
}

int64_t audio_call(struct guest *guest, const uint64_t a[6])
{
    if (a[0] == 2)
        return open_stream(guest, a[1], a[2]);
    if (a[0] == 0 || a[0] == 1) {
        snd_pcm_t *pcm;
        int error = open_pcm(&pcm);
        if (error)
            return a[0] == 0 ? 0 : error;
        snd_pcm_close(pcm);
        if (a[0] == 0) {
            if (a[2] && (error = guest_write(guest, a[1], &(uint64_t){1}, 8)))
                return error;
            return 1;
        }
        if (a[1] != 1)
            return -ENODEV;
        struct audio_device device = {
            .size = sizeof(device), .version = 1, .id = 1, .directions = 1, .format = 1,
            .rate = 48000, .channels = 2, .period = 256, .hardware_buffer = 2048,
            .max_streams = AUDIO_STREAMS, .max_buffer = AUDIO_MAX_BUFFER,
            .count = sizeof(rates) / sizeof(rates[0]), .name = "ALSA playback",
        };
        memcpy(device.rates, rates, sizeof(rates));
        error = audio_header(guest, a[2], sizeof(device));
        return error ? error : guest_write(guest, a[2], &device, sizeof(device));
    }
    struct audio *audio = guest->audio;
    if (a[0] == 11) {
        const struct audio_settings settings = {sizeof(settings), 1,
            audio ? audio->volume : UNITY, audio ? audio->muted : 0, 1, 0};
        int error = audio_header(guest, a[2], sizeof(settings));
        if (a[1] != 1)
            return -ENODEV;
        return error ? error : guest_write(guest, a[2], &settings, sizeof(settings));
    }
    if (a[0] == 12)
        return -EPERM;
    if (!audio || !a[1])
        return -ENOENT;
    size_t i = 0;
    while (i < AUDIO_STREAMS && audio->streams[i].id != a[1])
        i++;
    if (i == AUDIO_STREAMS)
        return -ENOENT;
    struct audio_stream *stream = &audio->streams[i];
    switch (a[0]) {
    case 3:
        return write_frames(guest, stream, a);
    case 4:
        return -EOPNOTSUPP;
    case 5:
        return control(stream, a[2]);
    case 6: {
        int error = audio_header(guest, a[2], sizeof(stream->status));
        if (error)
            return error;
        audio_status(stream);
        return guest_write(guest, a[2], &stream->status, sizeof(stream->status));
    }
    case 7: {
        int error = guest_check(guest, a[4], sizeof(uint32_t), PROT_WRITE);
        if (error)
            return error;
        int events = audio_wait(stream, a[2], (int32_t)a[3]);
        return events < 0 ? events : guest_write(guest, a[4], &(uint32_t){events}, 4);
    }
    case 8:
        if (a[2] > UNITY)
            return -EINVAL;
        stream->status.volume = a[2];
        return 0;
    case 9:
        if (a[2] > 1)
            return -EINVAL;
        stream->status.muted = a[2];
        return 0;
    case 10:
        snd_pcm_close(stream->pcm);
        *stream = (struct audio_stream){0};
        return 0;
    default:
        return -EINVAL;
    }
}
