#include <bits/time.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <poll.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>

#include <pipewire/pipewire.h>
#include <spa/buffer/buffer.h>
#include <spa/param/props.h>
#include <spa/param/video/format-utils.h>
#include <spa/utils/result.h>

#include "gamescope-capture.h"
#include "pipewire/loop.h"
#include "pipewire/main-loop.h"
#include "pipewire/stream.h"

#define MAX_BUFFERS 64
#define DEFAULT_WIDTH 1280
#define DEFAULT_HEIGHT 720
#define CAPTURE_QUEUE_MAX 16
#define INIT_TIMEOUT_MS 5000

typedef enum instance_state {
	INSTANCE_ERROR = -2,
	INSTANCE_DEINITIALIZING = -1,
	INSTANCE_UNINITIALIZED = 0,
	INSTANCE_INITIALIZED = 1,
} instance_state_t;

struct capture_frame_buffer {
	pthread_mutex_t *mutex;
	pthread_cond_t *cond;
	struct gamescope_frame **frame;
};

struct gamescope_frame_ref {
	atomic_int count;
};

struct gamescope_capture {
	instance_state_t state;
	struct pw_main_loop *loop;
	struct pw_stream *stream;
	struct spa_video_info format;
	int32_t stride;
	struct spa_rectangle size;
	pthread_t thread;
	int thread_created;

	pthread_mutex_t mutex;
	pthread_cond_t init_cond;

	struct capture_frame_buffer capture_frame_queue[CAPTURE_QUEUE_MAX];
	int capture_frame_queue_length;
	pthread_mutex_t capture_frame_queue_mutex;

	int trace_enabled;
	atomic_int frame_index;

	struct gamescope_frame *latest_frame;
	pthread_mutex_t latest_frame_mutex;

	char *pw_target_object;
};

static int trace(gamescope_capture_t *capture, const char *fmt, ...) {
	if (!capture || !capture->trace_enabled) {
		return 0;
	}
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	struct tm tm;
	localtime_r(&ts.tv_sec, &tm);
	char prefix[64];
	int prefix_len = snprintf(prefix, sizeof(prefix), "[gamescope-capture %02d:%02d:%02d.%06ld] ", tm.tm_hour, tm.tm_min,
														tm.tm_sec, ts.tv_nsec / 1000);
	char buffer[1024];
	va_list args;
	va_start(args, fmt);
	int trace_len = vsnprintf(buffer, sizeof(buffer), fmt, args);
	va_end(args);
	fwrite(prefix, 1, prefix_len, stderr);
	fwrite(buffer, 1, trace_len, stderr);
	fputc('\n', stderr);
	fflush(stderr);
	return trace_len;
}

static struct gamescope_frame *capture_frame_create(void) {
	struct gamescope_frame *frame = malloc(sizeof(struct gamescope_frame));
	if (frame == NULL) {
		return NULL;
	}
	frame->data = NULL;
	frame->width = 0;
	frame->height = 0;
	frame->size = 0;
	frame->ref = malloc(sizeof(struct gamescope_frame_ref));
	if (frame->ref == NULL) {
		free(frame);
		return NULL;
	}
	atomic_init(&frame->ref->count, 1);
	return frame;
}

static struct gamescope_frame *capture_frame_ref(struct gamescope_frame *frame) {
	if (frame == NULL || frame->ref == NULL) {
		return frame;
	}
	atomic_fetch_add(&frame->ref->count, 1);
	return frame;
}

void gamescope_capture_frame_unref(struct gamescope_frame *frame) {
	if (frame == NULL || frame->ref == NULL) {
		return;
	}
	if (atomic_fetch_sub(&frame->ref->count, 1) == 1) {
		if (frame->data != NULL) {
			free(frame->data);
		}
		free(frame->ref);
		free(frame);
	}
}

static void set_state_and_signal(gamescope_capture_t *capture, instance_state_t state) {
	pthread_mutex_lock(&capture->mutex);
	capture->state = state;
	pthread_cond_signal(&capture->init_cond);
	pthread_mutex_unlock(&capture->mutex);
}

static void pipewire_quit(void *data, int signal_number) {
	(void)signal_number;
	gamescope_capture_t *capture = (gamescope_capture_t *)data;
	pthread_mutex_lock(&capture->mutex);
	if (capture->loop) {
		pw_main_loop_quit(capture->loop);
	}
	pthread_mutex_unlock(&capture->mutex);
}

static void on_stream_state_changed(void *data, enum pw_stream_state old, enum pw_stream_state state,
																		const char *error) {
	gamescope_capture_t *capture = (gamescope_capture_t *)data;
	trace(capture, "Stream state changed from %s to %s", pw_stream_state_as_string(old),
				pw_stream_state_as_string(state));

	if (error) {
		trace(capture, "Stream error: %s", error);
		set_state_and_signal(capture, INSTANCE_ERROR);
		return;
	}

	if (state == PW_STREAM_STATE_STREAMING) {
		set_state_and_signal(capture, INSTANCE_INITIALIZED);
	} else if (state == PW_STREAM_STATE_PAUSED) {
		// set_state_and_signal(capture, INSTANCE_UNINITIALIZED);
	}
}

static void on_stream_param_changed(void *data, uint32_t id, const struct spa_pod *param) {
	gamescope_capture_t *capture = (gamescope_capture_t *)data;
	struct pw_stream *stream = capture->stream;
	uint8_t params_buffer[1024];
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(params_buffer, sizeof(params_buffer));
	const struct spa_pod *params[1];

	if (param == NULL || id != SPA_PARAM_Format)
		return;

	if (spa_format_parse(param, &capture->format.media_type, &capture->format.media_subtype) < 0)
		return;

	if (capture->format.media_type != SPA_MEDIA_TYPE_video || capture->format.media_subtype != SPA_MEDIA_SUBTYPE_raw)
		return;

	spa_format_video_raw_parse(param, &capture->format.info.raw);

	pthread_mutex_lock(&capture->mutex);
	capture->size = capture->format.info.raw.size;
	pthread_mutex_unlock(&capture->mutex);
	capture->stride = SPA_ROUND_UP_N(capture->size.width * 4, 4);

	params[0] = (const struct spa_pod *)spa_pod_builder_add_object(
		&b, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers, SPA_PARAM_BUFFERS_buffers,
		SPA_POD_CHOICE_RANGE_Int(8, 2, MAX_BUFFERS), SPA_PARAM_BUFFERS_blocks, SPA_POD_Int(1), SPA_PARAM_BUFFERS_size,
		SPA_POD_Int(capture->stride * capture->size.height), SPA_PARAM_BUFFERS_stride, SPA_POD_Int(capture->stride),
		SPA_PARAM_BUFFERS_dataType, SPA_POD_CHOICE_FLAGS_Int((1 << SPA_DATA_MemFd)));
	trace(capture, "Stream parameters changed: %dx%d, stride: %d", capture->size.width, capture->size.height,
				capture->stride);
	pw_stream_update_params(stream, params, 1);
}

static void on_process(void *data) {
	gamescope_capture_t *capture = (gamescope_capture_t *)data;
	struct pw_stream *stream = capture->stream;
	struct pw_buffer *b;
	struct spa_buffer *buf;

	b = NULL;
	while (true) {
		struct pw_buffer *t;
		if ((t = pw_stream_dequeue_buffer(stream)) == NULL)
			break;
		if (b)
			pw_stream_queue_buffer(stream, b);
		b = t;
	}
	if (b == NULL) {
		trace(capture, "out of buffers");
		return;
	}

	buf = b->buffer;
	for (int i = 0; i < buf->n_datas; i++) {
		struct spa_data *d = &buf->datas[i];
		if (d->type == SPA_DATA_MemFd) {
			if (d->flags & SPA_DATA_FLAG_READABLE && d->flags & SPA_DATA_FLAG_MAPPABLE) {
				if (d->data != NULL) {
					struct gamescope_frame *frame = capture_frame_create();
					if (!frame) {
						break;
					}
					frame->data = malloc(d->chunk->size);
					if (!frame->data) {
						trace(capture, "Failed to allocate memory for frame data");
						gamescope_capture_frame_unref(frame);
						break;
					}
					memcpy(frame->data, d->data + d->chunk->offset, d->chunk->size);
					frame->size = d->chunk->size;
					frame->width = capture->size.width;
					frame->height = capture->size.height;
					pw_stream_queue_buffer(stream, b);
					pthread_mutex_lock(&capture->latest_frame_mutex);
					if (capture->latest_frame) {
						gamescope_capture_frame_unref(capture->latest_frame);
					}
					capture->latest_frame = capture_frame_ref(frame);
					pthread_mutex_unlock(&capture->latest_frame_mutex);
					pthread_mutex_lock(&capture->capture_frame_queue_mutex);
					for (int q = 0; q < capture->capture_frame_queue_length; q++) {
						if (capture->capture_frame_queue[q].frame != NULL && *capture->capture_frame_queue[q].frame == NULL) {
							pthread_mutex_lock(capture->capture_frame_queue[q].mutex);
							*capture->capture_frame_queue[q].frame = capture_frame_ref(frame);
							pthread_cond_signal(capture->capture_frame_queue[q].cond);
							pthread_mutex_unlock(capture->capture_frame_queue[q].mutex);
						}
					}
					capture->capture_frame_queue_length = 0;
					pthread_mutex_unlock(&capture->capture_frame_queue_mutex);
					gamescope_capture_frame_unref(frame);
					return;
				}
			}
		}
		pw_stream_queue_buffer(stream, b);
	}
}

static struct spa_pod *build_format(gamescope_capture_t *capture, struct spa_pod_builder *b,
																		enum spa_video_format format) {
	(void)capture;
	struct spa_pod_frame f[3];

	spa_pod_builder_push_object(b, &f[0], SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat);
	spa_pod_builder_add(b, SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video), 0);
	spa_pod_builder_add(b, SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw), 0);
	spa_pod_builder_add(b, SPA_FORMAT_VIDEO_format, SPA_POD_Id(format), 0);

	struct spa_rectangle default_size = SPA_RECTANGLE(DEFAULT_WIDTH, DEFAULT_HEIGHT);
	struct spa_rectangle min_size = SPA_RECTANGLE(1, 1);
	struct spa_rectangle max_size = SPA_RECTANGLE(65535, 65535);

	struct spa_fraction frac1 = SPA_FRACTION(60, 1);
	struct spa_fraction frac2 = SPA_FRACTION(0, 1);
	struct spa_fraction frac3 = SPA_FRACTION(120, 1);

	spa_pod_builder_add(b, SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_RANGE_Rectangle(&default_size, &min_size, &max_size), 0);
	spa_pod_builder_add(b, SPA_FORMAT_VIDEO_framerate, SPA_POD_CHOICE_RANGE_Fraction(&frac1, &frac2, &frac3), 0);

	return (struct spa_pod *)spa_pod_builder_pop(b, &f[0]);
}

static int build_formats(gamescope_capture_t *capture, struct spa_pod_builder *b, const struct spa_pod **params) {
	int n_params = 0;
	params[n_params++] = build_format(capture, b, SPA_VIDEO_FORMAT_BGRx);
	return n_params;
}

static void reneg_format(void *data, uint64_t expiration) {
	(void)expiration;
	gamescope_capture_t *capture = (gamescope_capture_t *)data;
	uint8_t buffer[1024];
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
	const struct spa_pod *params[2];
	uint32_t n_params;

	if (capture->format.info.raw.format == 0)
		return;

	n_params = build_formats(capture, &b, params);

	pw_stream_update_params(capture->stream, params, n_params);
}

static void *capture_thread(void *arg) {
	gamescope_capture_t *capture = (gamescope_capture_t *)arg;
	struct pw_properties *props;
	uint8_t buffer[1024];
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
	const struct spa_pod *params[2];
	int res, n_params;
	static const struct pw_stream_events stream_events = {
		.version = PW_VERSION_STREAM_EVENTS,
		.state_changed = on_stream_state_changed,
		.param_changed = on_stream_param_changed,
		.process = on_process,
	};

	pthread_setname_np(pthread_self(), "capture-thread");

	int argc = 0;
	char **argv = NULL;
	pw_init(&argc, &argv);
	pthread_mutex_lock(&capture->mutex);
	capture->loop = pw_main_loop_new(NULL);
	struct pw_main_loop *loop = capture->loop;
	pthread_mutex_unlock(&capture->mutex);
	if (!loop) {
		trace(capture, "Failed to create PipeWire main loop");
		set_state_and_signal(capture, INSTANCE_ERROR);
		pw_deinit();
		return NULL;
	}

	pw_loop_add_signal(pw_main_loop_get_loop(loop), SIGINT, pipewire_quit, capture);
	pw_loop_add_signal(pw_main_loop_get_loop(loop), SIGTERM, pipewire_quit, capture);
	props =
		pw_properties_new(PW_KEY_MEDIA_TYPE, "Video", PW_KEY_MEDIA_CATEGORY, "Capture", PW_KEY_MEDIA_ROLE, "Camera", NULL);
	if (!props) {
		trace(capture, "Failed to create PipeWire properties");
		set_state_and_signal(capture, INSTANCE_ERROR);
		pw_main_loop_destroy(loop);
		pthread_mutex_lock(&capture->mutex);
		if (capture->loop == loop) {
			capture->loop = NULL;
		}
		pthread_mutex_unlock(&capture->mutex);
		pw_deinit();
		return NULL;
	}

	pw_properties_set(props, PW_KEY_TARGET_OBJECT, capture->pw_target_object ? capture->pw_target_object : "gamescope");
	capture->stream =
		pw_stream_new_simple(pw_main_loop_get_loop(loop), "gamescope-capture", props, &stream_events, capture);
	if (!capture->stream) {
		trace(capture, "Failed to create PipeWire stream");
		set_state_and_signal(capture, INSTANCE_ERROR);
		pw_main_loop_destroy(loop);
		pthread_mutex_lock(&capture->mutex);
		if (capture->loop == loop) {
			capture->loop = NULL;
		}
		pthread_mutex_unlock(&capture->mutex);
		pw_deinit();
		return NULL;
	}

	n_params = build_formats(capture, &b, params);
	if ((res = pw_stream_connect(capture->stream, PW_DIRECTION_INPUT, PW_ID_ANY,
															 PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS, params, n_params)) < 0) {
		trace(capture, "Failed to connect stream: %s", spa_strerror(res));
		set_state_and_signal(capture, INSTANCE_ERROR);
		pw_stream_destroy(capture->stream);
		capture->stream = NULL;
		pw_main_loop_destroy(loop);
		pthread_mutex_lock(&capture->mutex);
		if (capture->loop == loop) {
			capture->loop = NULL;
		}
		pthread_mutex_unlock(&capture->mutex);
		pw_deinit();
		return NULL;
	}

	pw_loop_add_event(pw_main_loop_get_loop(loop), reneg_format, capture);
	pw_main_loop_run(loop);
	trace(capture, "Capture thread exiting");

	if (capture->stream) {
		pw_stream_disconnect(capture->stream);
		pw_stream_destroy(capture->stream);
		capture->stream = NULL;
	}
	if (loop) {
		pw_main_loop_destroy(loop);
		pthread_mutex_lock(&capture->mutex);
		if (capture->loop == loop) {
			capture->loop = NULL;
		}
		pthread_mutex_unlock(&capture->mutex);
	}
	pw_deinit();
	return NULL;
}

static void ts_add_ns(struct timespec *ts, long long ns) {
	ts->tv_sec += ns / 1000000000;
	ts->tv_nsec += ns % 1000000000;
	if (ts->tv_nsec >= 1000000000) {
		ts->tv_sec += 1;
		ts->tv_nsec -= 1000000000;
	}
}

gamescope_capture_t *gamescope_capture_new(const char *pw_target_object) {
	if (!pw_target_object || pw_target_object[0] == '\0') {
		return NULL;
	}

	gamescope_capture_t *capture = calloc(1, sizeof(gamescope_capture_t));
	if (!capture) {
		return NULL;
	}

	capture->state = INSTANCE_UNINITIALIZED;
	capture->pw_target_object = strdup(pw_target_object);
	capture->trace_enabled = 0;
	atomic_init(&capture->frame_index, 0);

	char *env = getenv("GAMESCOPE_CAPTURE_TRACE");
	if (env && strcmp(env, "1") == 0) {
		capture->trace_enabled = 1;
	}

	pthread_mutex_init(&capture->mutex, NULL);
	pthread_cond_init(&capture->init_cond, NULL);
	pthread_mutex_init(&capture->capture_frame_queue_mutex, NULL);
	pthread_mutex_init(&capture->latest_frame_mutex, NULL);

	pthread_attr_t attr;
	pthread_attr_init(&attr);
	if (pthread_create(&capture->thread, &attr, capture_thread, capture) != 0) {
		trace(capture, "Failed to create capture thread");
		pthread_attr_destroy(&attr);
		pthread_mutex_destroy(&capture->latest_frame_mutex);
		pthread_mutex_destroy(&capture->capture_frame_queue_mutex);
		pthread_cond_destroy(&capture->init_cond);
		pthread_mutex_destroy(&capture->mutex);
		free(capture->pw_target_object);
		free(capture);
		return NULL;
	}
	pthread_attr_destroy(&attr);
	capture->thread_created = 1;

	pthread_mutex_lock(&capture->mutex);
	while (capture->state == INSTANCE_UNINITIALIZED) {
		struct timespec timeout_ts;
		clock_gettime(CLOCK_REALTIME, &timeout_ts);
		ts_add_ns(&timeout_ts, INIT_TIMEOUT_MS * 1000000LL);
		int wait_ret = pthread_cond_timedwait(&capture->init_cond, &capture->mutex, &timeout_ts);
		if (wait_ret == ETIMEDOUT) {
			trace(capture, "Capture init timed out");
			capture->state = INSTANCE_ERROR;
			if (capture->loop) {
				pw_main_loop_quit(capture->loop);
			}
			pthread_mutex_unlock(&capture->mutex);
			pthread_join(capture->thread, NULL);
			pthread_mutex_destroy(&capture->latest_frame_mutex);
			pthread_mutex_destroy(&capture->capture_frame_queue_mutex);
			pthread_cond_destroy(&capture->init_cond);
			pthread_mutex_destroy(&capture->mutex);
			free(capture->pw_target_object);
			free(capture);
			return NULL;
		}
		if (capture->state == INSTANCE_ERROR) {
			trace(capture, "Capture thread encountered an error during initialization");
			pthread_mutex_unlock(&capture->mutex);
			if (capture->loop) {
				pw_main_loop_quit(capture->loop);
			}
			pthread_join(capture->thread, NULL);
			pthread_mutex_destroy(&capture->latest_frame_mutex);
			pthread_mutex_destroy(&capture->capture_frame_queue_mutex);
			pthread_cond_destroy(&capture->init_cond);
			pthread_mutex_destroy(&capture->mutex);
			free(capture->pw_target_object);
			free(capture);
			return NULL;
		}
	}
	pthread_mutex_unlock(&capture->mutex);
	return capture;
}

static int capture_frame_queue_remove(gamescope_capture_t *capture, struct gamescope_frame **frame) {
	pthread_mutex_lock(&capture->capture_frame_queue_mutex);
	int idx = -1;
	for (int i = 0; i < capture->capture_frame_queue_length; i++) {
		if (capture->capture_frame_queue[i].frame == frame) {
			idx = i;
			break;
		}
	}
	if (idx < 0) {
		trace(capture, "Frame not found in queue");
		pthread_mutex_unlock(&capture->capture_frame_queue_mutex);
		return idx;
	}
	for (int i = idx; i < capture->capture_frame_queue_length - 1; i++) {
		capture->capture_frame_queue[i] = capture->capture_frame_queue[i + 1];
	}
	capture->capture_frame_queue_length--;
	pthread_mutex_unlock(&capture->capture_frame_queue_mutex);
	return idx;
}

int gamescope_capture_frame(gamescope_capture_t *capture, struct gamescope_frame **out_frame) {
	if (!capture) {
		return EINVAL;
	}

	pthread_mutex_lock(&capture->mutex);
	if (capture->state != INSTANCE_INITIALIZED) {
		int ret = capture->state == INSTANCE_ERROR ? EIO : ENOTCONN;
		pthread_mutex_unlock(&capture->mutex);
		trace(capture, "Capture system not initialized");
		return ret;
	}
	pthread_mutex_unlock(&capture->mutex);
	if (out_frame == NULL) {
		trace(capture, "Output frame pointer is NULL");
		return EINVAL;
	}
	pthread_mutex_lock(&capture->capture_frame_queue_mutex);
	int frame_idx = atomic_fetch_add(&capture->frame_index, 1);
	struct timespec start_ts;
	if (capture->capture_frame_queue_length >= CAPTURE_QUEUE_MAX) {
		pthread_mutex_unlock(&capture->capture_frame_queue_mutex);
		trace(capture, "Capture frame queue is full");
		return EBUSY;
	}
	pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
	pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
	struct capture_frame_buffer *buffer = &capture->capture_frame_queue[capture->capture_frame_queue_length++];
	buffer->mutex = &mutex;
	buffer->cond = &cond;
	*out_frame = NULL;
	buffer->frame = out_frame;
	trace(capture, "Requesting frame #%d, pos: %d", frame_idx, capture->capture_frame_queue_length - 1);
	clock_gettime(CLOCK_REALTIME, &start_ts);
	pthread_mutex_unlock(&capture->capture_frame_queue_mutex);
	pthread_mutex_lock(&mutex);
	int stub_frame = 0;
	int timed_out = 0;
	while (*out_frame == NULL) {
		struct timespec timeout_ts = start_ts;
		ts_add_ns(&timeout_ts, 35 * 1000000LL);
		if (pthread_cond_timedwait(&cond, &mutex, &timeout_ts) == ETIMEDOUT) {
			pthread_mutex_unlock(&mutex);
			timed_out = 1;
			trace(capture, "Timed out waiting for frame data");
			if (capture_frame_queue_remove(capture, out_frame) >= 0) {
				trace(capture, "Removed frame #%d from queue", frame_idx);
			}
			if (*out_frame == NULL) {
				struct gamescope_frame *stub_frame_ptr = NULL;
				pthread_mutex_lock(&capture->latest_frame_mutex);
				if (capture->latest_frame) {
					stub_frame_ptr = capture_frame_ref(capture->latest_frame);
				}
				pthread_mutex_unlock(&capture->latest_frame_mutex);
				if (stub_frame_ptr) {
					stub_frame = 1;
					*out_frame = stub_frame_ptr;
				} else {
					stub_frame = 2;
					stub_frame_ptr = capture_frame_create();
					if (stub_frame_ptr) {
						pthread_mutex_lock(&capture->mutex);
						int width = capture->size.width > 0 ? capture->size.width : DEFAULT_WIDTH;
						int height = capture->size.height > 0 ? capture->size.height : DEFAULT_HEIGHT;
						pthread_mutex_unlock(&capture->mutex);
						stub_frame_ptr->data = malloc(width * height * 4);
						if (stub_frame_ptr->data) {
							memset(stub_frame_ptr->data, 0, width * height * 4);
							stub_frame_ptr->size = width * height * 4;
							stub_frame_ptr->width = width;
							stub_frame_ptr->height = height;
							*out_frame = stub_frame_ptr;
						} else {
							gamescope_capture_frame_unref(stub_frame_ptr);
						}
					}
				}
			}
			break;
		}
	}

	if (!timed_out) {
		pthread_mutex_unlock(&mutex);
	}
	pthread_mutex_destroy(&mutex);
	pthread_cond_destroy(&cond);
	if (capture->trace_enabled) {
		struct timespec end_ts;
		clock_gettime(CLOCK_REALTIME, &end_ts);
		double elapsed_ms = (end_ts.tv_sec - start_ts.tv_sec) * 1000.0 + (end_ts.tv_nsec - start_ts.tv_nsec) / 1000000.0;
		trace(capture, "Captured frame #%d: %dx%d (%zd bytes) in %.2f ms %s", frame_idx, (*out_frame)->width,
					(*out_frame)->height, (*out_frame)->size, elapsed_ms,
					stub_frame == 1 ? "(stub latest frame)" : (stub_frame == 2 ? "(stub blank frame)" : ""));
	}
	return 0;
}

int gamescope_capture_destory(gamescope_capture_t *capture) {
	if (!capture) {
		return 0;
	}

	pthread_mutex_lock(&capture->mutex);
	if (capture->state == INSTANCE_DEINITIALIZING) {
		pthread_mutex_unlock(&capture->mutex);
		return 0;
	}
	capture->state = INSTANCE_DEINITIALIZING;
	pthread_mutex_unlock(&capture->mutex);

	if (capture->loop) {
		pw_main_loop_quit(capture->loop);
	}

	pthread_mutex_lock(&capture->capture_frame_queue_mutex);
	capture->capture_frame_queue_length = 0;
	pthread_mutex_unlock(&capture->capture_frame_queue_mutex);

	pthread_mutex_lock(&capture->latest_frame_mutex);
	if (capture->latest_frame) {
		gamescope_capture_frame_unref(capture->latest_frame);
		capture->latest_frame = NULL;
	}
	pthread_mutex_unlock(&capture->latest_frame_mutex);

	if (capture->thread_created) {
		pthread_join(capture->thread, NULL);
		capture->thread_created = 0;
	}

	pthread_mutex_destroy(&capture->latest_frame_mutex);
	pthread_mutex_destroy(&capture->capture_frame_queue_mutex);
	pthread_cond_destroy(&capture->init_cond);
	pthread_mutex_destroy(&capture->mutex);

	free(capture->pw_target_object);
	free(capture);
	return 0;
}
