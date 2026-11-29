/**
 * RPiPlay - An open-source AirPlay mirroring server for Raspberry Pi
 * Copyright (C) 2019 Florian Draschbacher
 * Modified for:
 * UxPlay - An open-source AirPlay mirroring server
 * Copyright (C) 2021-23 F. Duncanh
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software Foundation,
 * Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301  USA
 */

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <gst/gst.h>
#include <gst/app/gstappsrc.h>
#include "audio_renderer.h"
#define SECOND_IN_NSECS 1000000000UL

#define NFORMATS 2     /* set to 4 to enable AAC_LD and PCM:  allowed, but  never seen in real-world use */

static GstClockTime audio_pts_origin = GST_CLOCK_TIME_NONE;
static GstClockTime audio_last_out_pts = GST_CLOCK_TIME_NONE;
static char audio_output_device[512] = "default";

typedef enum {
    AUDIO_CMD_START,
    AUDIO_CMD_STOP,
    AUDIO_CMD_FLUSH,
    AUDIO_CMD_PUSH,
    AUDIO_CMD_QUIT,
} audio_command_type;

typedef struct {
    audio_command_type type;
    unsigned char ct;
    unsigned char *data;
    unsigned int data_len;
    unsigned short seqnum;
    uint64_t ntp_time;
} audio_command_t;

static GAsyncQueue *audio_command_queue = NULL;
static GThread *audio_command_thread = NULL;

static void audio_start_now(unsigned char ct);
static void audio_stop_now(void);
static void audio_flush_now(void);
static void audio_push_now(unsigned char *data, int *data_len,
                           unsigned short *seqnum, uint64_t *ntp_time);
static gpointer audio_command_worker(gpointer unused);
static GstPadProbeReturn audio_sink_probe_cb(GstPad *, GstPadProbeInfo *,
                                             gpointer);
#define AUDIO_PTS_GAP_NS 250000000ULL
static logger_t *logger = NULL;
const char * format[NFORMATS];

static const gchar *avdec_aac = "avdec_aac";
static const gchar *avdec_alac = "avdec_alac";
static gboolean aac = FALSE;
static gboolean alac = FALSE;
static gboolean render_audio = FALSE;
static gboolean async = FALSE;
static gboolean vsync = FALSE;
static gboolean sync = FALSE;
static gboolean audio_pacing_arrival = TRUE;
static double audio_output_peak = -1.0;
static uint64_t audio_output_last_ns = 0;
static uint64_t audio_pushed_frames = 0;
static gint audio_sink_buffers = 0;
static FILE *audio_pcm_dump = NULL;
static guint64 audio_pcm_dump_bytes = 0;
static gboolean audio_sink_caps_logged = FALSE;

static void audio_force_base_time(GstElement *pipeline) {
    if (!pipeline) {
        return;
    }
    /* appsrc PTS starts at zero for every connection.  Anchor the pipeline
     * base time to the clock at the moment the audio stream starts so a
     * synced sink treats PTS 0 as "play now" instead of a timestamp from the
     * distant past.  The original base time can be stale when the engine has
     * been running for hours. */
    GstClock *clock = gst_element_get_clock(pipeline);
    const GstClockTime now = clock ? gst_clock_get_time(clock) : GST_CLOCK_TIME_NONE;
    if (clock) {
        gst_object_unref(clock);
    }
    gst_element_set_base_time(pipeline, now);
    const GstClockTime base = gst_element_get_base_time(pipeline);
    logger_log(logger, LOGGER_INFO,
               "audio pipeline base time=%" GST_TIME_FORMAT
               " (clock now=%" GST_TIME_FORMAT ")",
               GST_TIME_ARGS(base), GST_TIME_ARGS(now));
}

static void audio_reset_output_stats(void) {
    audio_output_peak = -1.0;
    audio_output_last_ns = 0;
    audio_pushed_frames = 0;
    g_atomic_int_set(&audio_sink_buffers, 0);
    if (audio_pcm_dump) {
        fclose(audio_pcm_dump);
        audio_pcm_dump = NULL;
    }
    audio_pcm_dump_bytes = 0;
    audio_sink_caps_logged = FALSE;
    audio_pts_origin = GST_CLOCK_TIME_NONE;
    audio_last_out_pts = GST_CLOCK_TIME_NONE;
}
static gboolean audio_rtp = FALSE;

typedef struct audio_renderer_s {
    GstElement *appsrc; 
    GstElement *pipeline;
    GstElement *volume;
    GstBus *bus;
    unsigned char ct;
} audio_renderer_t ;
static audio_renderer_t *renderer_type[NFORMATS];
static audio_renderer_t *renderer = NULL;

/* GStreamer Caps strings for Airplay-defined audio compression types (ct) */

/* ct = 1; linear PCM (uncompressed): 44100/16/2, S16LE */
static const char lpcm_caps[]="audio/x-raw,rate=(int)44100,channels=(int)2,format=S16LE,layout=interleaved";

/* ct = 2; codec_data is ALAC magic cookie:  44100/16/2 spf = 352 */    
static const char alac_caps[] = "audio/x-alac,mpegversion=(int)4,channnels=(int)2,rate=(int)44100,stream-format=raw,codec_data=(buffer)"
                           "00000024""616c6163""00000000""00000160""0010280a""0e0200ff""00000000""00000000""0000ac44";

/* ct = 4; codec_data from MPEG v4 ISO 14996-3 Section 1.6.2.1:  AAC-LC 44100/2 spf = 1024 */
static const char aac_lc_caps[] ="audio/mpeg,mpegversion=(int)4,channnels=(int)2,rate=(int)44100,stream-format=raw,codec_data=(buffer)1210";

/* ct = 8; codec_data from MPEG v4 ISO 14996-3 Section 1.6.2.1: AAC_ELD 44100/2  spf = 480 */
static const char aac_eld_caps[] ="audio/mpeg,mpegversion=(int)4,channnels=(int)2,rate=(int)44100,stream-format=raw,codec_data=(buffer)f8e85000";

static gboolean check_plugins (void)
{
    GstRegistry *registry = NULL;
    const gchar *needed[] = { "app", "libav", "playback", "autodetect", "videoparsersbad",  NULL};
    const gchar *gst[] = {"plugins-base", "libav", "plugins-base", "plugins-good", "plugins-bad", NULL};
    registry = gst_registry_get ();
    gboolean ret = TRUE;
    for (int i = 0; i < g_strv_length ((gchar **) needed); i++) {
        GstPlugin *plugin = NULL;
        plugin = gst_registry_find_plugin (registry, needed[i]);
        if (!plugin) {
            g_print ("Required gstreamer plugin '%s' not found\n"
                     "Missing plugin is contained in  '[GStreamer 1.x]-%s'\n",needed[i], gst[i]);
            ret = FALSE;
            continue;
        }
        gst_object_unref (plugin);
        plugin = NULL;
    }
    if (ret == FALSE) {
        g_print ("\nif the plugin is installed, but not found, your gstreamer registry may have been corrupted.\n"
                 "to rebuild it when gstreamer next starts, clear your gstreamer cache with:\n"
                 "\"rm -rf ~/.cache/gstreamer-1.0\"\n\n");
    }
    return ret;
}

static gboolean check_plugin_feature (const gchar *needed_feature)
{
    GstPluginFeature *plugin_feature = NULL;
    GstRegistry *registry = gst_registry_get ();
    gboolean ret = TRUE;

    plugin_feature = gst_registry_find_feature (registry, needed_feature, GST_TYPE_ELEMENT_FACTORY);
    if (!plugin_feature) {
        g_print ("Required gstreamer libav plugin feature '%s' not found:\n\n"
	         "This may be missing because the FFmpeg package used by GStreamer-1.x-libav is incomplete.\n"
	         "(Some distributions provide an incomplete FFmpeg due to License or Patent issues:\n"
	         "in such cases a complete version for that distribution is usually made available elsewhere)\n",
	         needed_feature);
        ret = FALSE;
    } else {
        gst_object_unref (plugin_feature);
        plugin_feature = NULL;
    }
    if (ret == FALSE) {
        g_print ("\nif the plugin feature is installed, but not found, your gstreamer registry may have been corrupted.\n"
                 "to rebuild it when gstreamer next starts, clear your gstreamer cache with:\n"
                 "\"rm -rf ~/.cache/gstreamer-1.0\"\n\n");
    }
    return ret;
}

bool gstreamer_init(){
    gst_init(NULL,NULL);    
    return (bool) check_plugins ();
}

void audio_renderer_init(logger_t *render_logger, const char* audiosink, const bool* audio_sync, const bool* video_sync, const char *artp_pipeline) {
    GError *error = NULL;
    GstCaps *caps = NULL;
    audio_rtp = (bool) strlen(artp_pipeline);
    if (audio_rtp) {
        g_print("*** Audio RTP mode enabled: sending to %s\n", artp_pipeline);
    }

    logger = render_logger;
    const char *audio_pacing_env = g_getenv("UXPLAY_AUDIO_PACING");
    audio_pacing_arrival =
        !(audio_pacing_env != NULL
          && strcmp(audio_pacing_env, "airplay") == 0);
    logger_log(logger, LOGGER_INFO, "Audio pacing mode: %s",
               audio_pacing_arrival ? "arrival" : "airplay");
    
    aac = check_plugin_feature (avdec_aac);
    alac = check_plugin_feature (avdec_alac);

    for (int i = 0; i < NFORMATS ; i++) {
        renderer_type[i] = (audio_renderer_t *)  calloc(1,sizeof(audio_renderer_t));
        g_assert(renderer_type[i]);
        GString *launch = g_string_new("appsrc name=audio_source ! ");
        g_string_append(launch, "queue ! ");
        switch (i) {
        case 0:    /* AAC-ELD */
        case 2:    /* AAC-LC */
            if (aac) g_string_append(launch, "avdec_aac ! ");
            break;
        case 1:    /* ALAC */
            if (alac) g_string_append(launch, "avdec_alac ! ");
            break;
        case 3:   /*PCM*/
            break;
        default:
            break;
        }
        g_string_append (launch, "audioconvert ! ");
        g_string_append (launch, "audioresample ! ");    /* wasapisink must resample from 44.1 kHz to 48 kHz */
        /* A small jitter buffer before the sink absorbs RTP/network
         * irregularity.  Without it an arrival-paced sink underruns on the
         * first packet gap and produces the tearing users hear. */
        g_string_append (launch,
                         "queue name=audio_jitter min-threshold-time=200000000 "
                         "max-size-time=1000000000 max-size-buffers=0 ! ");
        g_string_append (launch, "volume name=volume ! ");

        if (!audio_rtp) {
            /* Normal path: local audio output */
            g_string_append (launch, "level name=audio_level post-messages=true ! ");
            g_string_append (launch, audiosink);
            g_string_append (launch, " name=audio_sink");
            switch(i) {
            case 1:  /*ALAC*/
                if (!audio_pacing_arrival && *audio_sync) {
                    g_string_append (launch, " sync=true");
                    async = TRUE;
                } else {
                    g_string_append (launch, " sync=false");
                    async = FALSE;
                }
                break;
            default:
                if (!audio_pacing_arrival && *video_sync) {
                    g_string_append (launch, " sync=true");
                    vsync = TRUE;
                } else {
                    g_string_append (launch, " sync=false");
                    vsync = FALSE;
                }
                break;
            }
        } else {
            /* RTP path: send decoded PCM over RTP */
            /* rtpL16pay requires S16BE (big-endian) format */
            g_string_append (launch, "audioconvert ! audio/x-raw,format=S16BE,rate=44100,channels=2 ! ");
            g_string_append (launch, "rtpL16pay ");
            g_string_append (launch, artp_pipeline);
        }
        renderer_type[i]->pipeline  = gst_parse_launch(launch->str, &error);
	if (error) {
          g_error ("gst_parse_launch error (audio %d):\n %s\n", i+1, error->message);
          g_clear_error (&error);
        }

        g_assert (renderer_type[i]->pipeline);

        GstElement *sink_elem =
            gst_bin_get_by_name(GST_BIN(renderer_type[i]->pipeline), "audio_sink");
        if (sink_elem != NULL) {
            if (g_object_class_find_property(G_OBJECT_GET_CLASS(sink_elem), "async")) {
                g_object_set(sink_elem, "async", FALSE, NULL);
            }
            if (g_object_class_find_property(G_OBJECT_GET_CLASS(sink_elem), "sync")) {
                g_object_set(sink_elem, "sync", !audio_pacing_arrival, NULL);
            }
            /* Use the multimedia role instead of the wasapisink default
             * "console" role so Windows does not route this stream to a
             * different default endpoint than a normal media application. */
            if (g_object_class_find_property(G_OBJECT_GET_CLASS(sink_elem), "role")) {
                g_object_set(sink_elem, "role", 1 /* multimedia */, NULL);
            }
            if (g_object_class_find_property(G_OBJECT_GET_CLASS(sink_elem), "device")) {
                gchar *device = NULL;
                g_object_get(sink_elem, "device", &device, NULL);
                g_strlcpy(audio_output_device,
                          device && *device ? device : "default",
                          sizeof(audio_output_device));
                g_free(device);
            }
            GstPad *sink_pad = gst_element_get_static_pad(sink_elem, "sink");
            if (sink_pad) {
                gst_pad_add_probe(sink_pad, GST_PAD_PROBE_TYPE_BUFFER,
                                  audio_sink_probe_cb, NULL, NULL);
                gst_object_unref(sink_pad);
            }
            gst_object_unref(sink_elem);
        }
        /* Do not force the system clock here.  wasapisink/wasapi2sink provide
         * their own audio clock; replacing it with the system clock makes a
         * synced sink reject every appsrc buffer. */
        /* gst_pipeline_use_clock(GST_PIPELINE_CAST(renderer_type[i]->pipeline), clock); */
        renderer_type[i]->bus = gst_element_get_bus(renderer_type[i]->pipeline);
        renderer_type[i]->appsrc = gst_bin_get_by_name (GST_BIN (renderer_type[i]->pipeline), "audio_source");
        renderer_type[i]->volume = gst_bin_get_by_name (GST_BIN (renderer_type[i]->pipeline), "volume");
        switch (i) {
        case 0:
            caps =  gst_caps_from_string(aac_eld_caps);
            renderer_type[i]->ct = 8;
            format[i] = "AAC-ELD 44100/2";
            break;
        case 1:
            caps =  gst_caps_from_string(alac_caps);
            renderer_type[i]->ct = 2;
            format[i] = "ALAC 44100/16/2";
            break;
        case 2:
            caps =  gst_caps_from_string(aac_lc_caps);
            renderer_type[i]->ct = 4;
            format[i] = "AAC-LC 44100/2";
            break;
        case 3:
            caps =  gst_caps_from_string(lpcm_caps);
            renderer_type[i]->ct = 1;
            format[i] = "PCM 44100/16/2 S16LE";
            break;
        default:
            break;
        }
        logger_log(logger, LOGGER_DEBUG, "Audio format %d: %s",i+1,format[i]);
        logger_log(logger, LOGGER_DEBUG, "GStreamer audio pipeline %d: \"%s\"", i+1, launch->str);
        g_string_free(launch, TRUE);
        g_object_set(renderer_type[i]->appsrc, "caps", caps, "stream-type", 0, "is-live", TRUE, "format", GST_FORMAT_TIME, NULL);
        g_object_set(renderer_type[i]->appsrc, "max-bytes", 200000, "block", FALSE, NULL);
        gst_caps_unref(caps);
    }

    if (!audio_command_queue) {
        audio_command_queue = g_async_queue_new();
        audio_command_thread = g_thread_new("audio-renderer",
                                             audio_command_worker, NULL);
    }
}

static void audio_stop_now() {
    audio_reset_output_stats();
    if (renderer) {
        gst_app_src_end_of_stream(GST_APP_SRC(renderer->appsrc));
        gst_element_set_state (renderer->pipeline, GST_STATE_NULL);
        renderer = NULL;
    }
}

void audio_renderer_stop() {
    /* Stop synchronously: a queued STOP behind a blocked appsrc push can keep
     * the engine thread waiting forever. Setting the pipeline to NULL first
     * unblocks any pending push; the worker then sees renderer == NULL. */
    audio_reset_output_stats();
    if (renderer) {
        gst_app_src_end_of_stream(GST_APP_SRC(renderer->appsrc));
        gst_element_set_state(renderer->pipeline, GST_STATE_NULL);
        renderer = NULL;
    }
}

static void get_renderer_type(unsigned char *ct, int *id) {
    render_audio = FALSE;
    *id = -1;
    for (int i = 0; i < NFORMATS; i++) {
        if (renderer_type[i]->ct == *ct) {
	    *id = i;
            break;
        }
    }
    switch (*id) {
    case 2:
    case 0:
        if (aac) {
            render_audio = TRUE;
        } else {
            logger_log(logger, LOGGER_INFO, "*** GStreamer libav plugin feature avdec_aac is missing, cannot decode AAC audio");
        }
        sync = vsync;
        break;
    case 1:
        if (alac) {
            render_audio = TRUE;
        } else {
            logger_log(logger, LOGGER_INFO, "*** GStreamer libav plugin feature avdec_alac is missing, cannot decode ALAC audio");
        }
        sync = async;
        break;
    case 3:
        render_audio = TRUE;
	sync = FALSE;
        break;
    default:
        break;
    }
}

static void audio_start_now(unsigned char ct) {
    int id = -1;
    audio_reset_output_stats();
    get_renderer_type(&ct, &id);
    if (id >= 0 && renderer) {
        if(ct != renderer->ct) {
            gst_app_src_end_of_stream(GST_APP_SRC(renderer->appsrc));
            gst_element_set_state (renderer->pipeline, GST_STATE_NULL);
            logger_log(logger, LOGGER_INFO, "changed audio connection, format %s", format[id]);
            renderer = renderer_type[id];
            gst_element_set_state (renderer->pipeline, GST_STATE_PLAYING);
        }
    } else if (id >= 0) {
        logger_log(logger, LOGGER_INFO, "start audio connection, format %s", format[id]);
        renderer = renderer_type[id];
        gst_element_set_state (renderer->pipeline, GST_STATE_PLAYING);
    } else {
        logger_log(logger, LOGGER_ERR, "unknown audio compression type ct = %d", ct);
        return;
    }

    GstState state = GST_STATE_VOID_PENDING;
    GstState pending = GST_STATE_VOID_PENDING;
    const GstStateChangeReturn state_ret =
        gst_element_get_state(renderer->pipeline, &state, &pending,
                              100 * GST_MSECOND);
    audio_force_base_time(renderer->pipeline);
    double sink_volume = -1.0;
    gboolean sink_mute = FALSE;
    GstElement *sink = gst_bin_get_by_name(
        GST_BIN(renderer->pipeline), "audio_sink");
    if (sink) {
        if (g_object_class_find_property(G_OBJECT_GET_CLASS(sink), "volume")) {
            g_object_get(sink, "volume", &sink_volume, NULL);
        }
        if (g_object_class_find_property(G_OBJECT_GET_CLASS(sink), "mute")) {
            g_object_get(sink, "mute", &sink_mute, NULL);
        }
        gst_object_unref(sink);
    }
    logger_log(logger, LOGGER_INFO,
               "audio start state=%s pending=%s ret=%s device=%s volume=%.2f mute=%d",
               gst_element_state_get_name(state),
               gst_element_state_get_name(pending),
               gst_element_state_change_return_get_name(state_ret),
               audio_output_device, sink_volume, sink_mute ? 1 : 0);
}

void audio_renderer_start(unsigned char *ct) {
    if (!audio_command_queue || !ct) {
        if (ct) audio_start_now(*ct);
        return;
    }
    audio_command_t *command = g_new0(audio_command_t, 1);
    command->type = AUDIO_CMD_START;
    command->ct = *ct;
    g_async_queue_push(audio_command_queue, command);
}

void audio_renderer_render_buffer(unsigned char* data, int *data_len, unsigned short *seqnum, uint64_t *ntp_time) {
    if (!audio_command_queue || !render_audio || !data || !data_len
        || *data_len <= 0) {
        return;
    }
    audio_command_t *command = g_new0(audio_command_t, 1);
    command->type = AUDIO_CMD_PUSH;
    command->data_len = (unsigned int)*data_len;
    command->data = g_malloc(command->data_len);
    memcpy(command->data, data, command->data_len);
    command->seqnum = seqnum ? *seqnum : 0;
    command->ntp_time = ntp_time ? *ntp_time : 0;
    /* Bound the queue: if the audio worker is stalled, dropping new packets is
     * safer than letting the RTP thread allocate without limit. */
    if (g_async_queue_length(audio_command_queue) > 1000) {
        g_free(command->data);
        g_free(command);
        return;
    }
    g_async_queue_push(audio_command_queue, command);
}

static void audio_push_now(unsigned char* data, int *data_len, unsigned short *seqnum, uint64_t *ntp_time) {
    GstBuffer *buffer = NULL;

    if (!render_audio) return;    /* do nothing unless render_audio == TRUE */

    const GstClockTime raw_pts = (GstClockTime) *ntp_time;
    GstClockTime pts = raw_pts;
    const guint samples_per_packet =
        (renderer->ct == 2) ? 352U : 480U;
    const GstClockTime packet_duration = gst_util_uint64_scale_int(
        GST_SECOND, samples_per_packet, 44100);
    static unsigned int audio_pts_logs = 0;
    if (audio_pts_logs < 10) {
        logger_log(logger, LOGGER_INFO,
                   "audio buffer seq=%u pts=%" GST_TIME_FORMAT
                   " origin=%" GST_TIME_FORMAT " sync=%d",
                   seqnum ? (unsigned int)*seqnum : 0, GST_TIME_ARGS(raw_pts),
                   GST_TIME_ARGS(audio_pts_origin), sync ? 1 : 0);
        ++audio_pts_logs;
    }
    if (sync) {
        /* Never drop a valid audio packet because the sender's NTP baseline
         * moved backwards. Build a local monotonic timeline from the first
         * packet and re-anchor only when the sender timeline jumps. */
        if (!GST_CLOCK_TIME_IS_VALID(audio_pts_origin)
            || raw_pts < audio_pts_origin) {
            audio_pts_origin = raw_pts;
            audio_last_out_pts = 0;
        }
        GstClockTime out_pts = raw_pts - audio_pts_origin;
        if (GST_CLOCK_TIME_IS_VALID(audio_last_out_pts)
            && out_pts > audio_last_out_pts + packet_duration
                              + AUDIO_PTS_GAP_NS) {
            logger_log(logger, LOGGER_WARNING,
                       "audio PTS discontinuity: re-anchoring sender gap %.3f s",
                       (double)(out_pts - audio_last_out_pts) / SECOND_IN_NSECS);
            audio_pts_origin = raw_pts - (audio_last_out_pts + packet_duration);
            out_pts = audio_last_out_pts + packet_duration;
        }
        audio_last_out_pts = out_pts;
        pts = out_pts;
    }
    if (data_len == 0 || renderer == NULL) return;

    /* all audio received seems to be either ct = 8 (AAC_ELD 44100/2 spf 460 ) AirPlay Mirror protocol *
     * or ct = 2 (ALAC 44100/16/2 spf 352) AirPlay protocol.                                           *
     * first byte data[0] of ALAC frame is 0x20,                                                       *
     * first byte of AAC_ELD is 0x8c, 0x8d or 0x8e: 0x100011(00,01,10) in modern devices               *
     *                   but is 0x80, 0x81 or 0x82: 0x100000(00,01,10) in ios9, ios10 devices          *
     * first byte of AAC_LC should be 0xff (ADTS) (but has never been  seen).                          */
    
    buffer = gst_buffer_new_allocate(NULL, *data_len, NULL);
    g_assert(buffer != NULL);
    //g_print("audio latency %8.6f\n", (double) latency / SECOND_IN_NSECS);
    if (sync) {
        GST_BUFFER_PTS(buffer) = pts;
        GST_BUFFER_DURATION(buffer) = packet_duration;
    }
    gst_buffer_fill(buffer, 0, data, *data_len);
    bool valid = false;
    switch (renderer->ct){
    case 8: /*AAC-ELD*/
        switch (data[0]){
        case 0x8c:
        case 0x8d:
        case 0x8e:
        case 0x80:
        case 0x81:
        case 0x82:
            valid = true;
            break;          
        default:
            valid = false;
            break;
        }
        break;
    case 2: /*ALAC*/
        valid = (data[0] == 0x20);
        break;
    case 4:  /*AAC_LC */
        valid = (data[0] == 0xff );
 	break;
    default:
        valid = true;
        break;
    }
    if (valid) {
        const GstFlowReturn push_result =
            gst_app_src_push_buffer(GST_APP_SRC(renderer->appsrc), buffer);
        if (push_result != GST_FLOW_OK) {
            logger_log(logger, LOGGER_WARNING,
                       "audio appsrc push_buffer returned %s",
                       gst_flow_get_name(push_result));
        } else {
            audio_pushed_frames++;
        }
    } else {
        logger_log(logger, LOGGER_ERR, "*** ERROR invalid  audio frame (compression_type %d) skipped ", renderer->ct);
        logger_log(logger, LOGGER_ERR, "***       first byte of invalid frame was  0x%2.2x ", (unsigned int) data[0]);
    }
}

static gpointer audio_command_worker(gpointer /*unused*/) {
    for (;;) {
        audio_command_t *command = g_async_queue_pop(audio_command_queue);
        if (!command) continue;
        if (command->type == AUDIO_CMD_QUIT) {
            g_free(command->data);
            g_free(command);
            break;
        }
        switch (command->type) {
        case AUDIO_CMD_START:
            audio_start_now(command->ct);
            break;
        case AUDIO_CMD_STOP:
            audio_stop_now();
            break;
        case AUDIO_CMD_FLUSH:
            audio_flush_now();
            break;
        case AUDIO_CMD_PUSH: {
            int data_len = (int)command->data_len;
            unsigned short seqnum = command->seqnum;
            uint64_t ntp_time = command->ntp_time;
            audio_push_now(command->data, &data_len, &seqnum, &ntp_time);
            break;
        }
        default:
            break;
        }
        g_free(command->data);
        g_free(command);
    }
    return NULL;
}

void audio_renderer_set_volume(double volume) {
    volume = (volume > 10.0) ? 10.0 : volume;
    volume = (volume < 0.0) ? 0.0 : volume;
    g_object_set(renderer->volume, "volume", volume, NULL);
}

static void audio_flush_now() {
    if (!renderer || !renderer->pipeline || !renderer->appsrc) {
        return;
    }
    /* Preserve session totals and last output evidence across a flush. */
    audio_pts_origin = GST_CLOCK_TIME_NONE;
    audio_last_out_pts = GST_CLOCK_TIME_NONE;
    logger_log(logger, LOGGER_WARNING,
               "audio renderer flush: restarting audio pipeline after gap");
    gst_element_set_state(renderer->pipeline, GST_STATE_READY);
    gst_element_set_state(renderer->pipeline, GST_STATE_PLAYING);
    GstState state = GST_STATE_VOID_PENDING;
    GstState pending = GST_STATE_VOID_PENDING;
    const GstStateChangeReturn state_ret =
        gst_element_get_state(renderer->pipeline, &state, &pending, 0);
    audio_force_base_time(renderer->pipeline);
    logger_log(logger, LOGGER_WARNING,
               "audio pipeline state after restart: %s pending=%s ret=%s",
               gst_element_state_get_name(state),
               gst_element_state_get_name(pending),
               gst_element_state_change_return_get_name(state_ret));
}

void audio_renderer_flush() {
    if (!audio_command_queue) {
        audio_flush_now();
        return;
    }
    audio_command_t *command = g_new0(audio_command_t, 1);
    command->type = AUDIO_CMD_FLUSH;
    g_async_queue_push(audio_command_queue, command);
}

int audio_renderer_restart(void) {
    if (!renderer || !renderer->pipeline) {
        return -1;
    }

    /* A queued FLUSH cannot run while the worker is blocked inside
     * gst_app_src_push_buffer().  Dropping the pipeline to NULL releases that
     * push synchronously, then the worker can process the new START command. */
    const unsigned char ct = renderer->ct;
    logger_log(logger, LOGGER_WARNING,
               "audio sink stall: restarting audio pipeline (ct=%u)",
               (unsigned int)ct);
    gst_element_set_state(renderer->pipeline, GST_STATE_NULL);
    renderer = NULL;
    audio_renderer_start(&ct);
    return 0;
}

uint64_t audio_renderer_get_sink_buffer_count(void) {
    return (uint64_t)g_atomic_int_get(&audio_sink_buffers);
}

const char *audio_renderer_get_output_device(void) {
    return audio_output_device;
}

static double audio_level_peak_from_serialized(const GValue *value) {
    if (!value) {
        return -G_MAXDOUBLE;
    }
    gchar *text = gst_value_serialize(value);
    if (!text) {
        return -G_MAXDOUBLE;
    }
    double max_peak = -G_MAXDOUBLE;
    const char *cursor = text;
    while (*cursor) {
        if (*cursor == '-' || g_ascii_isdigit(*cursor)) {
            char *end = NULL;
            const double parsed = g_ascii_strtod(cursor, &end);
            if (end && end > cursor) {
                max_peak = MAX(max_peak, parsed);
                cursor = end;
                continue;
            }
        }
        ++cursor;
    }
    g_free(text);
    return max_peak;
}

static GstPadProbeReturn audio_sink_probe_cb(GstPad *pad, GstPadProbeInfo *info,
                                             gpointer) {
    if (!info || !(GST_PAD_PROBE_INFO_TYPE(info) & GST_PAD_PROBE_TYPE_BUFFER)) {
        return GST_PAD_PROBE_OK;
    }
    GstBuffer *buffer = GST_PAD_PROBE_INFO_BUFFER(info);
    if (!buffer) {
        return GST_PAD_PROBE_OK;
    }
    if (!audio_sink_caps_logged) {
        GstCaps *caps = gst_pad_get_current_caps(pad);
        if (caps) {
            gchar *text = gst_caps_to_string(caps);
            logger_log(logger, LOGGER_INFO, "audio sink caps: %s", text);
            g_free(text);
            gst_caps_unref(caps);
        }
        audio_sink_caps_logged = TRUE;
    }
    const char *dump_path = g_getenv("UXPLAY_AUDIO_PCM_DUMP");
    if (dump_path && *dump_path && audio_pcm_dump_bytes < 64ULL * 1024 * 1024) {
        if (!audio_pcm_dump) {
            audio_pcm_dump = fopen(dump_path, "wb");
            if (audio_pcm_dump) {
                logger_log(logger, LOGGER_INFO,
                           "audio PCM dump started: %s", dump_path);
            } else {
                logger_log(logger, LOGGER_ERR,
                           "audio PCM dump could not open %s", dump_path);
            }
        }
        if (audio_pcm_dump) {
            GstMapInfo map;
            if (gst_buffer_map(buffer, &map, GST_MAP_READ)) {
                fwrite(map.data, 1, map.size, audio_pcm_dump);
                audio_pcm_dump_bytes += map.size;
                gst_buffer_unmap(buffer, &map);
            }
        }
    }
    g_atomic_int_inc(&audio_sink_buffers);
    return GST_PAD_PROBE_OK;
}

void audio_renderer_get_output_stats(double *peak, uint64_t *age_ms, uint64_t *pushed) {
    if (peak) {
        *peak = audio_output_peak;
    }
    if (pushed) {
        *pushed = audio_pushed_frames;
    }
    if (age_ms) {
        if (audio_output_last_ns == 0) {
            *age_ms = UINT64_MAX;
        } else {
            const uint64_t now = (uint64_t)g_get_real_time() * 1000ULL;
            *age_ms = now > audio_output_last_ns
                          ? (now - audio_output_last_ns) / 1000000ULL
                          : 0;
        }
    }
}

void audio_renderer_destroy() {
    audio_renderer_stop();
    if (audio_command_queue) {
        audio_command_t *quit = g_new0(audio_command_t, 1);
        quit->type = AUDIO_CMD_QUIT;
        g_async_queue_push(audio_command_queue, quit);
        if (audio_command_thread) {
            g_thread_join(audio_command_thread);
            audio_command_thread = NULL;
        }
        g_async_queue_unref(audio_command_queue);
        audio_command_queue = NULL;
    }
    for (int i = 0; i < NFORMATS ; i++ ) {
        gst_object_unref (renderer_type[i]->bus);
        renderer_type[i]->bus = NULL;
        gst_object_unref (renderer_type[i]->volume);
        renderer_type[i]->volume = NULL;
        gst_object_unref (renderer_type[i]->appsrc);
        renderer_type[i]->appsrc = NULL;
        gst_object_unref (renderer_type[i]->pipeline);
        renderer_type[i]->pipeline = NULL;
        free(renderer_type[i]);
    }
}

static gboolean gstreamer_audio_pipeline_bus_callback(GstBus *bus, GstMessage *message, void *loop) {
    switch (GST_MESSAGE_TYPE(message)) {
    case GST_MESSAGE_ERROR: {
        GError *err = NULL;
        gchar *debug = NULL;
        gst_message_parse_error (message, &err, &debug);
        logger_log(logger, LOGGER_INFO, "GStreamer error (audio): %s %s", GST_MESSAGE_SRC_NAME(message),err->message);
        g_error_free(err);
        g_free(debug);
        if (renderer->appsrc) {
            gst_app_src_end_of_stream (GST_APP_SRC(renderer->appsrc));
        }
        gst_bus_set_flushing(bus, TRUE);
        gst_element_set_state (renderer->pipeline, GST_STATE_READY);
        g_main_loop_quit( (GMainLoop *) loop);
	break;
    }
    case GST_MESSAGE_EOS:
        logger_log(logger, LOGGER_INFO, "GStreamer: End-Of-Stream (audio)");
        break;
    case GST_MESSAGE_ELEMENT:
      // many "level" messages may be sent
        {
            const GstStructure *structure = gst_message_get_structure(message);
            if (structure != NULL && gst_structure_has_name(structure, "level")) {
                static gboolean logged_level_structure = FALSE;
                if (!logged_level_structure) {
                    gchar *text = gst_structure_to_string(structure);
                    logger_log(logger, LOGGER_INFO,
                               "first audio level message: %s", text);
                    g_free(text);
                    logged_level_structure = TRUE;
                }
                const GValue *peak = gst_structure_get_value(structure, "peak");
                double max_peak = -G_MAXDOUBLE;
                if (peak != NULL && GST_VALUE_HOLDS_ARRAY(peak)) {
                    const guint size = gst_value_array_get_size(peak);
                    for (guint i = 0; i < size; ++i) {
                        const GValue *value = gst_value_array_get_value(peak, i);
                        if (value != NULL && G_VALUE_HOLDS_DOUBLE(value)) {
                            max_peak = MAX(max_peak, g_value_get_double(value));
                        } else if (value != NULL && G_VALUE_HOLDS_FLOAT(value)) {
                            max_peak = MAX(max_peak, (double)g_value_get_float(value));
                        }
                    }
                } else if (peak != NULL && GST_VALUE_HOLDS_LIST(peak)) {
                    const guint size = gst_value_list_get_size(peak);
                    for (guint i = 0; i < size; ++i) {
                        const GValue *value = gst_value_list_get_value(peak, i);
                        if (value != NULL && G_VALUE_HOLDS_DOUBLE(value)) {
                            max_peak = MAX(max_peak, g_value_get_double(value));
                        } else if (value != NULL && G_VALUE_HOLDS_FLOAT(value)) {
                            max_peak = MAX(max_peak, (double)g_value_get_float(value));
                        }
                    }
                } else if (peak != NULL && G_VALUE_HOLDS_DOUBLE(peak)) {
                    max_peak = g_value_get_double(peak);
                } else if (peak != NULL && G_VALUE_HOLDS_FLOAT(peak)) {
                    max_peak = (double)g_value_get_float(peak);
                }
                if (max_peak > -G_MAXDOUBLE / 2.0) {
                    audio_output_peak = max_peak;
                } else {
                    /* Defensive fallback for GStreamer builds whose level
                     * array inner values are not double/float. */
                    const double serialized =
                        audio_level_peak_from_serialized(peak);
                    if (serialized > -G_MAXDOUBLE / 2.0) {
                        audio_output_peak = serialized;
                    }
                }
                {
                    static gboolean logged_level_parse = FALSE;
                    if (!logged_level_parse) {
                        logger_log(logger, LOGGER_INFO,
                                   "audio level parse: type=%s stored=%.3f",
                                   peak ? G_VALUE_TYPE_NAME(peak) : "none",
                                   audio_output_peak);
                        logged_level_parse = TRUE;
                    }
                }
                audio_output_last_ns =
                    (uint64_t)g_get_real_time() * 1000ULL;
            }
        }
        break;
    default:
        /* unhandled message */
        logger_log(logger, LOGGER_DEBUG,"GStreamer unhandled audio bus message: src = %s type = %s",
                   GST_MESSAGE_SRC_NAME(message), GST_MESSAGE_TYPE_NAME(message));
        break;
    }
    return TRUE;
}

unsigned int audio_renderer_listen(void *loop, int id) {
    g_assert(id >= 0 && id < NFORMATS);
    return (unsigned int) gst_bus_add_watch(renderer_type[id]->bus,(GstBusFunc)
                                            gstreamer_audio_pipeline_bus_callback, (gpointer) loop); 
}
