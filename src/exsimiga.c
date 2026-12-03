/*
 * ExSiMiGa - Extremely Simplistic Midi Gate
 * -----------------------------------------
 * A CLAP audio effect that opens when it receives MIDI and closes when the
 * MIDI stops. No GUI. Three automatable parameters: Attack, Release, Invert.
 *
 * Behaviour:
 *   - Any note-on opens the gate; the gate stays open while at least one note
 *     is held (the sustain pedal / CC64 is honored so held notes keep it open).
 *   - When all notes are released the gate closes, shaped by the Release time.
 *   - Invert flips the open/closed state, so the gate passes audio while no
 *     MIDI is playing and mutes while notes are held.
 *   - Attack / Release are one-pole smoothing times. A tiny minimum is enforced
 *     so that even at 0 ms the gate is sample-accurate yet click-free.
 *
 * This is intentionally a single, dependency-free C file using only the
 * vendored CLAP headers.
 */

#include <clap/entry.h>
#include <clap/plugin.h>
#include <clap/factory/plugin-factory.h>
#include <clap/host.h>
#include <clap/process.h>
#include <clap/audio-buffer.h>
#include <clap/events.h>
#include <clap/ext/audio-ports.h>
#include <clap/ext/note-ports.h>
#include <clap/ext/params.h>

#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <math.h>
#include <stdint.h>

/* ------------------------------------------------------------------ */
/* Configuration                                                       */
/* ------------------------------------------------------------------ */

#define EXSIMIGA_ID        "com.arena.exsimiga"
#define EXSIMIGA_NAME      "ExSiMiGa"
#define EXSIMIGA_VERSION   "0.1.0"
#define EXSIMIGA_VENDOR    "Arena"

/* Default parameter values (milliseconds for time params). */
#define DEFAULT_ATTACK_MS   0.0
#define DEFAULT_RELEASE_MS  0.0

/* Parameter ids (stable, never change). */
enum {
    PARAM_ATTACK  = 1,
    PARAM_RELEASE = 2,
    PARAM_INVERT  = 3
};

/* The gate's smoothing time constant is floored to this many samples so that
 * even a 0 ms setting produces a short, click-free ramp instead of a hard step.
 */
#define MIN_TAU_SAMPLES 2.0

/* Declared audio channel count. CLAP hosts up/down-mix to match. */
#define EXSIMIGA_CHANNELS 2

/* ------------------------------------------------------------------ */
/* Instance state                                                      */
/* ------------------------------------------------------------------ */

typedef struct {
    clap_plugin_t plugin;     /* must be first */
    clap_host_t  *host;

    double sample_rate;

    /* Automatable parameters (plain values, ms for time params, 0/1 for invert). */
    double attack_ms;
    double release_ms;
    double invert;            /* 0.0 = normal, 1.0 = inverted */

    /* DSP */
    double env;               /* current gain [0..1] */
    double attack_coeff;
    double release_coeff;

    /* MIDI note tracking (per MIDI key 0..127) */
    uint8_t note_on[128];        /* currently pressed */
    uint8_t note_sustained[128]; /* released while sustain pedal held */
    uint32_t sounding_count;     /* number of keys currently sounding */
    uint8_t sustain;             /* sustain pedal state */
} exsimiga_t;

/* ------------------------------------------------------------------ */
/* Small helpers                                                       */
/* ------------------------------------------------------------------ */

/* Convert a time (seconds) into a one-pole coefficient for the given rate.
 * A minimum time constant keeps the ramp click-free even at 0 ms. */
static double time_to_coeff(double seconds, double sample_rate)
{
    if (seconds < 0) seconds = 0;
    double tau = seconds;
    double min_tau = MIN_TAU_SAMPLES / sample_rate;
    if (tau < min_tau) tau = min_tau;
    double dt = 1.0 / sample_rate;
    return 1.0 - exp(-dt / tau);
}

static void update_sounding(exsimiga_t *self, uint8_t before, uint8_t after)
{
    if (after && !before)      self->sounding_count++;
    else if (!after && before) self->sounding_count--;
}

static void note_on(exsimiga_t *self, int16_t key)
{
    if (key < 0 || key > 127) return;
    uint8_t before = self->note_on[key] || self->note_sustained[key];
    self->note_on[key] = 1;
    self->note_sustained[key] = 0;
    uint8_t after = self->note_on[key] || self->note_sustained[key];
    update_sounding(self, before, after);
}

static void note_off(exsimiga_t *self, int16_t key, uint8_t force)
{
    if (key < 0 || key > 127) return;
    uint8_t before = self->note_on[key] || self->note_sustained[key];
    self->note_on[key] = 0;
    if (force)
        self->note_sustained[key] = 0;
    else if (self->sustain)
        self->note_sustained[key] = 1;   /* held under sustain, release later */
    else
        self->note_sustained[key] = 0;
    uint8_t after = self->note_on[key] || self->note_sustained[key];
    update_sounding(self, before, after);
}

static void set_sustain(exsimiga_t *self, uint8_t on)
{
    if (self->sustain == on) return;
    self->sustain = on;
    if (!on) {
        /* Release every note that was held only by the sustain pedal. */
        for (int k = 0; k < 128; k++) {
            if (self->note_sustained[k]) {
                uint8_t before = self->note_on[k] || self->note_sustained[k];
                self->note_sustained[k] = 0;
                uint8_t after = self->note_on[k] || self->note_sustained[k];
                update_sounding(self, before, after);
            }
        }
    }
}

static void apply_param_value(exsimiga_t *self, clap_id id, double value)
{
    if (id == PARAM_ATTACK)       self->attack_ms = value;
    else if (id == PARAM_RELEASE) self->release_ms = value;
    else if (id == PARAM_INVERT)  self->invert = (value >= 0.5) ? 1.0 : 0.0;
}

/* Handle a raw MIDI 1.0 message (3 bytes). */
static void handle_midi(exsimiga_t *self, const uint8_t *d)
{
    uint8_t status = d[0] & 0xF0;
    if (status == 0x90) {                 /* note on */
        uint8_t note = d[1] & 127;
        uint8_t vel  = d[2];
        if (vel > 0) note_on(self, note);
        else         note_off(self, note, 0);
    } else if (status == 0x80) {          /* note off */
        note_off(self, (int16_t)(d[1] & 127), 0);
    } else if (status == 0xB0) {          /* control change */
        uint8_t cc  = d[1] & 127;
        uint8_t val = d[2];
        if (cc == 64) set_sustain(self, val >= 64);
    }
}

/* Handle a raw MIDI 2.0 message (stored as 4 bytes inside data[4]). */
static void handle_midi2(exsimiga_t *self, const uint8_t *b)
{
    uint8_t status = b[0] & 0xF0;
    if (status == 0x90) {
        uint8_t note = b[1] & 127;
        uint16_t vel = ((uint16_t)b[2] << 8) | b[3];
        if (vel > 0) note_on(self, note);
        else         note_off(self, note, 0);
    } else if (status == 0x80) {
        note_off(self, (int16_t)(b[1] & 127), 0);
    } else if (status == 0xB0) {
        uint8_t cc = b[1] & 127;
        uint16_t val = ((uint16_t)b[2] << 8) | b[3];
        if (cc == 64) set_sustain(self, val >= 8192);
    }
}

static void handle_event(exsimiga_t *self, const clap_event_header_t *h)
{
    if (h->space_id != CLAP_CORE_EVENT_SPACE_ID) return;

    switch (h->type) {
    case CLAP_EVENT_NOTE_ON:
        note_on(self, ((const clap_event_note_t *)h)->key);
        break;
    case CLAP_EVENT_NOTE_OFF:
        note_off(self, ((const clap_event_note_t *)h)->key, 0);
        break;
    case CLAP_EVENT_NOTE_END:
    case CLAP_EVENT_NOTE_CHOKE:
        note_off(self, ((const clap_event_note_t *)h)->key, 1);
        break;
    case CLAP_EVENT_MIDI:
        handle_midi(self, ((const clap_event_midi_t *)h)->data);
        break;
    case CLAP_EVENT_MIDI2:
        handle_midi2(self, (const uint8_t *)((const clap_event_midi2_t *)h)->data);
        break;
    case CLAP_EVENT_PARAM_VALUE: {
        const clap_event_param_value_t *pe = (const clap_event_param_value_t *)h;
        apply_param_value(self, pe->param_id, pe->value);
        break;
    }
    default:
        break;
    }
}

/* ------------------------------------------------------------------ */
/* Audio ports                                                         */
/* ------------------------------------------------------------------ */

static uint32_t audio_ports_count(const clap_plugin_t *p, bool is_input)
{
    (void)p;
    (void)is_input;
    return 1;
}

static bool audio_ports_get(const clap_plugin_t *p,
                            uint32_t index,
                            bool is_input,
                            clap_audio_port_info_t *info)
{
    (void)p;
    (void)index;
    memset(info, 0, sizeof(*info));
    info->id = is_input ? 0 : 1;
    snprintf(info->name, sizeof(info->name), is_input ? "Audio In" : "Audio Out");
    info->flags = CLAP_AUDIO_PORT_IS_MAIN;
    info->channel_count = EXSIMIGA_CHANNELS;
    info->port_type = CLAP_PORT_STEREO;
    info->in_place_pair = CLAP_INVALID_ID;
    return true;
}

static const clap_plugin_audio_ports_t exsimiga_audio_ports = {
    .count = audio_ports_count,
    .get   = audio_ports_get,
};

/* ------------------------------------------------------------------ */
/* Note ports                                                          */
/* ------------------------------------------------------------------ */

static uint32_t note_ports_count(const clap_plugin_t *p, bool is_input)
{
    (void)p;
    return is_input ? 1 : 0;
}

static bool note_ports_get(const clap_plugin_t *p,
                           uint32_t index,
                           bool is_input,
                           clap_note_port_info_t *info)
{
    (void)p;
    (void)index;
    if (!is_input) return false;
    memset(info, 0, sizeof(*info));
    info->id = 0;
    snprintf(info->name, sizeof(info->name), "Note In");
    info->supported_dialects = CLAP_NOTE_DIALECT_CLAP |
                               CLAP_NOTE_DIALECT_MIDI |
                               CLAP_NOTE_DIALECT_MIDI_MPE |
                               CLAP_NOTE_DIALECT_MIDI2;
    info->preferred_dialect = CLAP_NOTE_DIALECT_CLAP;
    return true;
}

static const clap_plugin_note_ports_t exsimiga_note_ports = {
    .count = note_ports_count,
    .get   = note_ports_get,
};

/* ------------------------------------------------------------------ */
/* Parameters                                                          */
/* ------------------------------------------------------------------ */

static uint32_t params_count(const clap_plugin_t *p)
{
    (void)p;
    return 3;
}

static bool params_get_info(const clap_plugin_t *p,
                            uint32_t index,
                            clap_param_info_t *info)
{
    (void)p;
    memset(info, 0, sizeof(*info));
    if (index == 0) {
        info->id = PARAM_ATTACK;
        snprintf(info->name, sizeof(info->name), "Attack");
        info->min_value = 0.0;
        info->max_value = 2000.0;
        info->default_value = DEFAULT_ATTACK_MS;
        info->flags = CLAP_PARAM_IS_AUTOMATABLE;
    } else if (index == 1) {
        info->id = PARAM_RELEASE;
        snprintf(info->name, sizeof(info->name), "Release");
        info->min_value = 0.0;
        info->max_value = 2000.0;
        info->default_value = DEFAULT_RELEASE_MS;
        info->flags = CLAP_PARAM_IS_AUTOMATABLE;
    } else if (index == 2) {
        info->id = PARAM_INVERT;
        snprintf(info->name, sizeof(info->name), "Invert");
        info->min_value = 0.0;
        info->max_value = 1.0;
        info->default_value = 0.0;
        info->flags = CLAP_PARAM_IS_AUTOMATABLE | CLAP_PARAM_IS_STEPPED;
    } else {
        return false;
    }
    return true;
}

static bool params_get_value(const clap_plugin_t *p, clap_id id, double *value)
{
    exsimiga_t *self = (exsimiga_t *)p->plugin_data;
    if (id == PARAM_ATTACK)       *value = self->attack_ms;
    else if (id == PARAM_RELEASE) *value = self->release_ms;
    else if (id == PARAM_INVERT)  *value = self->invert;
    else return false;
    return true;
}

static bool params_value_to_text(const clap_plugin_t *p,
                                 clap_id id,
                                 double value,
                                 char *out_buffer,
                                 uint32_t out_buffer_capacity)
{
    (void)p;
    if (id == PARAM_ATTACK || id == PARAM_RELEASE) {
        snprintf(out_buffer, out_buffer_capacity, "%.1f ms", value);
        return true;
    }
    if (id == PARAM_INVERT) {
        snprintf(out_buffer, out_buffer_capacity, value >= 0.5 ? "On" : "Off");
        return true;
    }
    return false;
}

static bool params_text_to_value(const clap_plugin_t *p,
                                 clap_id id,
                                 const char *display,
                                 double *value)
{
    (void)p;
    if (id == PARAM_INVERT) {
        if (!strcmp(display, "on") || !strcmp(display, "On") ||
            !strcmp(display, "1") || !strcmp(display, "true"))
            *value = 1.0;
        else if (!strcmp(display, "off") || !strcmp(display, "Off") ||
                 !strcmp(display, "0") || !strcmp(display, "false"))
            *value = 0.0;
        else
            return false;
        return true;
    }
    if (id == PARAM_ATTACK || id == PARAM_RELEASE) {
        *value = atof(display);
        return true;
    }
    return false;
}

static void params_flush(const clap_plugin_t *p,
                         const clap_input_events_t *in,
                         const clap_output_events_t *out)
{
    exsimiga_t *self = (exsimiga_t *)p->plugin_data;
    (void)out;

    /* Apply parameter changes the host pushed while we were not processing. */
    if (in) {
        uint32_t n = in->size(in);
        for (uint32_t i = 0; i < n; i++) {
            const clap_event_header_t *h = in->get(in, i);
            if (h->space_id != CLAP_CORE_EVENT_SPACE_ID) continue;
            if (h->type == CLAP_EVENT_PARAM_VALUE) {
                const clap_event_param_value_t *pe =
                    (const clap_event_param_value_t *)h;
                apply_param_value(self, pe->param_id, pe->value);
            }
        }
    }
}

static const clap_plugin_params_t exsimiga_params = {
    .count          = params_count,
    .get_info       = params_get_info,
    .get_value      = params_get_value,
    .value_to_text  = params_value_to_text,
    .text_to_value  = params_text_to_value,
    .flush          = params_flush,
};

/* ------------------------------------------------------------------ */
/* Descriptor                                                          */
/* ------------------------------------------------------------------ */

static const char *const exsimiga_features[] = {
    CLAP_PLUGIN_FEATURE_AUDIO_EFFECT,
    CLAP_PLUGIN_FEATURE_UTILITY,
    "gate",
    NULL,
};

static const clap_plugin_descriptor_t exsimiga_descriptor = {
    .clap_version = CLAP_VERSION,
    .id           = EXSIMIGA_ID,
    .name         = EXSIMIGA_NAME,
    .vendor       = EXSIMIGA_VENDOR,
    .url          = "https://github.com/arena/exsimiga",
    .version      = EXSIMIGA_VERSION,
    .description  = "Extremely Simplistic Midi Gate",
    .features     = exsimiga_features,
};

/* ------------------------------------------------------------------ */
/* Plugin lifecycle                                                    */
/* ------------------------------------------------------------------ */

static bool plugin_init(const clap_plugin_t *p)
{
    (void)p;
    return true;
}

static void plugin_destroy(const clap_plugin_t *p)
{
    exsimiga_t *self = (exsimiga_t *)p->plugin_data;
    free(self);
}

static bool plugin_activate(const clap_plugin_t *p,
                            double sample_rate,
                            uint32_t min_frames,
                            uint32_t max_frames)
{
    (void)min_frames;
    (void)max_frames;
    exsimiga_t *self = (exsimiga_t *)p->plugin_data;
    self->sample_rate = sample_rate;
    self->env = 0.0;
    self->sounding_count = 0;
    self->sustain = 0;
    memset(self->note_on, 0, sizeof(self->note_on));
    memset(self->note_sustained, 0, sizeof(self->note_sustained));
    return true;
}

static void plugin_deactivate(const clap_plugin_t *p)
{
    (void)p;
}

static bool plugin_start_processing(const clap_plugin_t *p)
{
    (void)p;
    return true;
}

static void plugin_stop_processing(const clap_plugin_t *p)
{
    (void)p;
}

static void plugin_reset(const clap_plugin_t *p)
{
    exsimiga_t *self = (exsimiga_t *)p->plugin_data;
    self->env = 0.0;
    self->sounding_count = 0;
    self->sustain = 0;
    memset(self->note_on, 0, sizeof(self->note_on));
    memset(self->note_sustained, 0, sizeof(self->note_sustained));
}

static clap_process_status plugin_process(const clap_plugin_t *p,
                                          const clap_process_t *process)
{
    exsimiga_t *self = (exsimiga_t *)p->plugin_data;

    if (!process->audio_inputs || !process->audio_outputs ||
        process->audio_inputs_count == 0 || process->audio_outputs_count == 0)
        return CLAP_PROCESS_CONTINUE;

    const clap_audio_buffer_t *in  = &process->audio_inputs[0];
    const clap_audio_buffer_t *out = &process->audio_outputs[0];
    if (!in->data32 || !out->data32)
        return CLAP_PROCESS_CONTINUE;

    uint32_t nch = in->channel_count;
    if (out->channel_count < nch) nch = out->channel_count;
    uint32_t nframes = process->frames_count;
    if (nframes == 0)
        return CLAP_PROCESS_CONTINUE;

    /* Recompute smoothing coefficients for the current parameters / rate. */
    double sr = self->sample_rate > 0 ? self->sample_rate : 44100.0;
    self->attack_coeff  = time_to_coeff(self->attack_ms  / 1000.0, sr);
    self->release_coeff = time_to_coeff(self->release_ms / 1000.0, sr);

    const clap_input_events_t *events = process->in_events;
    uint32_t nev = events ? events->size(events) : 0;
    uint32_t ei = 0;

    /* Sample-accurate processing: handle events at their sample offset, then
     * advance the envelope and apply it to every channel. */
    for (uint32_t i = 0; i < nframes; i++) {
        while (ei < nev) {
            const clap_event_header_t *h = events->get(events, ei);
            if (h->time > i) break;
            handle_event(self, h);
            ei++;
        }

        double target = (self->sounding_count > 0) ? 1.0 : 0.0;
        if (self->invert > 0.5) target = 1.0 - target;

        double coeff = (target > self->env) ? self->attack_coeff : self->release_coeff;
        self->env += (target - self->env) * coeff;
        if (self->env < 1e-6) self->env = 0.0;

        float g = (float)self->env;
        for (uint32_t c = 0; c < nch; c++) {
            const float *ib = in->data32[c];
            float *ob = out->data32[c];
            if (!ib || !ob) continue;
            ob[i] = ib[i] * g;
        }
    }

    /* Process any events scheduled at/after the block end for next time. */
    while (ei < nev) {
        handle_event(self, events->get(events, ei));
        ei++;
    }

    return CLAP_PROCESS_CONTINUE;
}

static const void *plugin_get_extension(const clap_plugin_t *p, const char *id)
{
    (void)p;
    if (!strcmp(id, CLAP_EXT_AUDIO_PORTS)) return &exsimiga_audio_ports;
    if (!strcmp(id, CLAP_EXT_NOTE_PORTS))  return &exsimiga_note_ports;
    if (!strcmp(id, CLAP_EXT_PARAMS))      return &exsimiga_params;
    return NULL;
}

static void plugin_on_main_thread(const clap_plugin_t *p)
{
    (void)p;
}

static const clap_plugin_t plugin_impl = {
    .desc              = &exsimiga_descriptor,
    .plugin_data       = NULL,
    .init              = plugin_init,
    .destroy           = plugin_destroy,
    .activate          = plugin_activate,
    .deactivate        = plugin_deactivate,
    .start_processing  = plugin_start_processing,
    .stop_processing   = plugin_stop_processing,
    .reset             = plugin_reset,
    .process           = plugin_process,
    .get_extension     = plugin_get_extension,
    .on_main_thread    = plugin_on_main_thread,
};

/* ------------------------------------------------------------------ */
/* Factory                                                             */
/* ------------------------------------------------------------------ */

static const clap_plugin_t *factory_create(const clap_plugin_factory_t *factory,
                                           const clap_host_t *host,
                                           const char *plugin_id)
{
    (void)factory;
    if (strcmp(plugin_id, EXSIMIGA_ID) != 0)
        return NULL;

    exsimiga_t *self = (exsimiga_t *)calloc(1, sizeof(exsimiga_t));
    if (!self) return NULL;

    self->plugin = plugin_impl;          /* copy the method table */
    self->plugin.plugin_data = self;
    self->host = (clap_host_t *)host;
    self->attack_ms = DEFAULT_ATTACK_MS;
    self->release_ms = DEFAULT_RELEASE_MS;
    self->invert = 0.0;
    self->env = 0.0;
    self->sounding_count = 0;
    self->sustain = 0;

    return &self->plugin;
}

static uint32_t factory_get_plugin_count(const clap_plugin_factory_t *factory)
{
    (void)factory;
    return 1;
}

static const clap_plugin_descriptor_t *factory_get_plugin_descriptor(
    const clap_plugin_factory_t *factory,
    uint32_t index)
{
    (void)factory;
    if (index != 0) return NULL;
    return &exsimiga_descriptor;
}

static const clap_plugin_factory_t exsimiga_factory = {
    .get_plugin_count        = factory_get_plugin_count,
    .get_plugin_descriptor   = factory_get_plugin_descriptor,
    .create_plugin           = factory_create,
};

/* ------------------------------------------------------------------ */
/* Entry point                                                         */
/* ------------------------------------------------------------------ */

static bool entry_init(const char *plugin_path)
{
    (void)plugin_path;
    return true;
}

static void entry_deinit(void) {}

static const void *entry_get_factory(const char *factory_id)
{
    if (!strcmp(factory_id, CLAP_PLUGIN_FACTORY_ID))
        return &exsimiga_factory;
    return NULL;
}

CLAP_EXPORT const clap_plugin_entry_t clap_entry = {
    CLAP_VERSION,
    entry_init,
    entry_deinit,
    entry_get_factory,
};

/* ------------------------------------------------------------------ */
/* Self-test (build with -DEXSIMIGA_SELFTEST)                          */
/* ------------------------------------------------------------------ */
#ifdef EXSIMIGA_SELFTEST
#include <stdio.h>

static double run(exsimiga_t *self, int on_frame, int off_frame,
                  int sus_on, int sus_off)
{
    self->sample_rate = 48000.0;
    self->attack_ms = 0;
    self->release_ms = 0;
    self->invert = 0;
    self->env = 0;
    self->sounding_count = 0;
    self->sustain = 0;
    memset(self->note_on, 0, 128);
    memset(self->note_sustained, 0, 128);

    double sr = self->sample_rate;
    self->attack_coeff  = time_to_coeff(0, sr);
    self->release_coeff = time_to_coeff(0, sr);

    double rest = 0;
    for (int i = 0; i < 200; i++) {
        if (sus_on >= 0 && i == sus_on) set_sustain(self, 1);
        if (sus_off >= 0 && i == sus_off) set_sustain(self, 0);
        if (i == on_frame)  note_on(self, 60);
        if (i == off_frame) note_off(self, 60, 0);

        double target = (self->sounding_count > 0) ? 1.0 : 0.0;
        double coeff = (target > self->env) ? self->attack_coeff
                                            : self->release_coeff;
        self->env += (target - self->env) * coeff;
        if (i > off_frame + 10) rest = self->env;
    }
    return rest;
}

int main(void)
{
    exsimiga_t s;
    double rest1 = run(&s, 10, 100, -1, -1);   /* open then close */
    double rest2 = run(&s, 10, 50, 40, 120);   /* sustain held past note-off */
    printf("rest after open/close   = %.6f (want ~0)\n", rest1);
    printf("rest after sustain hold = %.6f (want ~0)\n", rest2);
    if (rest1 < 1e-3 && rest2 < 1e-3) {
        printf("SELFTEST OK\n");
        return 0;
    }
    printf("SELFTEST FAIL\n");
    return 1;
}
#endif
