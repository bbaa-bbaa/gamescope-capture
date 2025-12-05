#include <stdarg.h>
#include <stdatomic.h>
#include <stddef.h>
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

struct capture_frame_buffer {
	pthread_mutex_t *mutex;
	pthread_cond_t *cond;
	struct gamescope_frame **frame;
};

struct gamescope_frame_ref {
	atomic_int count;
};

enum instance_state {
	INSTANCE_ERROR = -2,
	INSTANCE_DEINITIALIZING = -1,
	INSTANCE_UNINITIALIZED = 0,
	INSTANCE_INITIALIZED = 1,
};
static struct capture_thread_arg {
	int *argc;
	char ***argv;
	pthread_cond_t cond;
} init_arg;

static struct capture_instance {
	enum instance_state state;
	struct pw_main_loop *loop;
	struct pw_stream *stream;
	struct spa_video_info format;
	int32_t stride;
	struct spa_rectangle size;
	pthread_t thread;
} instance;

static pthread_mutex_t instance_mutex = PTHREAD_MUTEX_INITIALIZER;

static struct capture_frame_buffer capture_frame_queue[16];
static int capture_frame_queue_length = 0;
static pthread_mutex_t capture_frame_queue_mutex = PTHREAD_MUTEX_INITIALIZER;

static int trace_enabled = 0;
static atomic_int frame_index = 0;

static struct gamescope_frame *latest_frame = NULL;
static pthread_mutex_t latest_frame_mutex = PTHREAD_MUTEX_INITIALIZER;

static int trace(const char *fmt, ...) {
	if (!trace_enabled) {
		return 0;
	}
	va_list args;
	va_start(args, fmt);
	int ret = vfprintf(stderr, fmt, args);
	va_end(args);
	return ret;
}

static struct gamescope_frame *capture_frame_create(void) {
	struct gamescope_frame *frame = malloc(sizeof(struct gamescope_frame));
	if (frame == NULL) {
		trace("Failed to allocate memory for gamescope_frame\n");
		return NULL;
	}
	frame->data = NULL;
	frame->width = 0;
	frame->height = 0;
	frame->size = 0;
	frame->ref = malloc(sizeof(struct gamescope_frame_ref));
	if (frame->ref == NULL) {
		trace("Failed to allocate memory for gamescope_frame_ref\n");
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

void capture_frame_unref(struct gamescope_frame *frame) {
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

static void pipewire_quit(void *data, int signal_number) {
	struct capture_instance *instance = (struct capture_instance *)data;
	if (instance->loop) {
		capture_deinit();
	}
}

static void on_stream_state_changed(void *data, enum pw_stream_state old, enum pw_stream_state state,
																		const char *error) {
	struct capture_instance *instance = (struct capture_instance *)data;
	trace("Stream state changed from %s to %s\n", pw_stream_state_as_string(old), pw_stream_state_as_string(state));
	if (state == PW_STREAM_STATE_STREAMING) {
		pthread_mutex_lock(&instance_mutex);
		instance->state = INSTANCE_INITIALIZED;
		pthread_cond_signal(&init_arg.cond);
		pthread_mutex_unlock(&instance_mutex);
	}
	if (error) {
		trace("Stream error: %s\n", error);
		pthread_mutex_lock(&instance_mutex);
		instance->state = INSTANCE_ERROR;
		pthread_cond_signal(&init_arg.cond);
		pthread_mutex_unlock(&instance_mutex);
	}
}

static void on_stream_param_changed(void *data, uint32_t id, const struct spa_pod *param) {
	struct capture_instance *instance = (struct capture_instance *)data;
	struct pw_stream *stream = instance->stream;
	uint8_t params_buffer[1024];
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(params_buffer, sizeof(params_buffer));
	const struct spa_pod *params[1];

	if (param == NULL || id != SPA_PARAM_Format)
		return;

	if (spa_format_parse(param, &instance->format.media_type, &instance->format.media_subtype) < 0)
		return;

	if (instance->format.media_type != SPA_MEDIA_TYPE_video || instance->format.media_subtype != SPA_MEDIA_SUBTYPE_raw)
		return;

	spa_format_video_raw_parse(param, &instance->format.info.raw);

	pthread_mutex_lock(&instance_mutex);
	instance->size = instance->format.info.raw.size;
	pthread_mutex_unlock(&instance_mutex);
	instance->stride = SPA_ROUND_UP_N(instance->size.width * 4, 4);

	/* a SPA_TYPE_OBJECT_ParamBuffers object defines the acceptable size,
	 * number, stride etc of the buffers */
	params[0] = (const struct spa_pod *)spa_pod_builder_add_object(
		&b, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers, SPA_PARAM_BUFFERS_buffers,
		SPA_POD_CHOICE_RANGE_Int(8, 2, MAX_BUFFERS), SPA_PARAM_BUFFERS_blocks, SPA_POD_Int(1), SPA_PARAM_BUFFERS_size,
		SPA_POD_Int(instance->stride * instance->size.height), SPA_PARAM_BUFFERS_stride, SPA_POD_Int(instance->stride),
		SPA_PARAM_BUFFERS_dataType, SPA_POD_CHOICE_FLAGS_Int((1 << SPA_DATA_MemFd)));
	trace("Stream parameters changed: %dx%d, stride: %d\n", instance->size.width, instance->size.height,
				instance->stride);
	pw_stream_update_params(stream, params, 1);
}

static void on_process(void *data) {
	struct capture_instance *instance = (struct capture_instance *)data;
	struct pw_stream *stream = instance->stream;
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
		trace("out of buffers\n");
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
						trace("Failed to allocate memory for frame data\n");
						capture_frame_unref(frame);
						break;
					}
					memcpy(frame->data, d->data + d->chunk->offset, d->chunk->size);
					frame->size = d->chunk->size;
					frame->width = instance->size.width;
					frame->height = instance->size.height;
					pw_stream_queue_buffer(stream, b);
					pthread_mutex_lock(&latest_frame_mutex);
					if (latest_frame) {
						capture_frame_unref(latest_frame);
					}
					latest_frame = capture_frame_ref(frame);
					pthread_mutex_unlock(&latest_frame_mutex);
					pthread_mutex_lock(&capture_frame_queue_mutex);
					for (int i = 0; i < capture_frame_queue_length; i++) {
						if (capture_frame_queue[i].frame != NULL && *capture_frame_queue[i].frame == NULL) {
							pthread_mutex_lock(capture_frame_queue[i].mutex);
							*capture_frame_queue[i].frame = capture_frame_ref(frame);
							pthread_cond_signal(capture_frame_queue[i].cond);
							pthread_mutex_unlock(capture_frame_queue[i].mutex);
						}
					}
					capture_frame_queue_length = 0;
					pthread_mutex_unlock(&capture_frame_queue_mutex);
					capture_frame_unref(frame);
					return;
				}
			}
		}
		pw_stream_queue_buffer(stream, b);
	}
}

static struct spa_pod *build_format(struct capture_instance *interface, struct spa_pod_builder *b,
																		enum spa_video_format format) {
	struct spa_pod_frame f[3];
	int i, c;

	spa_pod_builder_push_object(b, &f[0], SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat);
	spa_pod_builder_add(b, SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video), 0);
	spa_pod_builder_add(b, SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw), 0);
	spa_pod_builder_add(b, SPA_FORMAT_VIDEO_format, SPA_POD_Id(format), 0);
	// spa_pod_builder_prop(b, SPA_FORMAT_VIDEO_modifier, SPA_POD_PROP_FLAG_MANDATORY);
	// spa_pod_builder_long(b, DRM_FORMAT_MOD_LINEAR);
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

static int build_formats(struct capture_instance *interface, struct spa_pod_builder *b, const struct spa_pod **params) {
	int n_params = 0;
	params[n_params++] = build_format(interface, b, SPA_VIDEO_FORMAT_BGRx);
	return n_params;
}

static void reneg_format(void *data, uint64_t expiration) {
	struct capture_instance *instance = (struct capture_instance *)data;
	uint8_t buffer[1024];
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
	const struct spa_pod *params[2];
	uint32_t n_params;

	if (instance->format.info.raw.format == 0)
		return;

	n_params = build_formats(data, &b, params);

	pw_stream_update_params(instance->stream, params, n_params);
}

static void *capture_thread(void *arg) {
	(void)arg;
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

	pw_init(init_arg.argc, init_arg.argv);
	instance.loop = pw_main_loop_new(NULL);
	pw_loop_add_signal(pw_main_loop_get_loop(instance.loop), SIGINT, pipewire_quit, &instance);
	pw_loop_add_signal(pw_main_loop_get_loop(instance.loop), SIGTERM, pipewire_quit, &instance);
	props =
		pw_properties_new(PW_KEY_MEDIA_TYPE, "Video", PW_KEY_MEDIA_CATEGORY, "Capture", PW_KEY_MEDIA_ROLE, "Camera", NULL);
	pw_properties_set(props, PW_KEY_TARGET_OBJECT, "gamescope");
	instance.stream =
		pw_stream_new_simple(pw_main_loop_get_loop(instance.loop), "gamescope-capture", props, &stream_events, &instance);
	n_params = build_formats(&instance, &b, params);
	if ((res = pw_stream_connect(instance.stream, PW_DIRECTION_INPUT, PW_ID_ANY,
															 PW_STREAM_FLAG_AUTOCONNECT |	 /* try to automatically connect this stream */
																 PW_STREAM_FLAG_MAP_BUFFERS, /* mmap the buffer data for us */
															 params, n_params)) < 0) {
		trace("Failed to connect stream: %s\n", spa_strerror(res));
	}
	pw_loop_add_event(pw_main_loop_get_loop(instance.loop), reneg_format, &instance);
	pw_main_loop_run(instance.loop);
	trace("Capture thread exiting\n");
	pw_stream_disconnect(instance.stream);
	pw_stream_destroy(instance.stream);
	pw_main_loop_destroy(instance.loop);
	pw_deinit();
	return NULL;
}

int capture_init(int argc, char *argv[]) {
	char *env = getenv("GAMESCOPE_CAPTURE_TRACE");
	if (env && strcmp(env, "1") == 0) {
		trace_enabled = 1;
	}
	pthread_attr_t attr;
	init_arg.argc = &argc;
	init_arg.argv = &argv;
	pthread_cond_init(&init_arg.cond, NULL);
	pthread_attr_init(&attr);
	if (pthread_create(&instance.thread, &attr, capture_thread, NULL) != 0) {
		trace("Failed to create capture thread\n");
		return EIO;
	}
	pthread_mutex_lock(&instance_mutex);
	while (instance.state == INSTANCE_UNINITIALIZED) {
		pthread_cond_wait(&init_arg.cond, &instance_mutex);
		if (instance.state == INSTANCE_ERROR) {
			trace("Capture thread encountered an error during initialization\n");
			pthread_mutex_unlock(&instance_mutex);
			pthread_cond_destroy(&init_arg.cond);
			pw_main_loop_quit(instance.loop);
			pthread_join(instance.thread, NULL);
			return EIO;
		}
	}
	pthread_mutex_unlock(&instance_mutex);
	pthread_cond_destroy(&init_arg.cond);
	return 0;
}

static int capture_frame_queue_remove(struct gamescope_frame **frame) {
	pthread_mutex_lock(&capture_frame_queue_mutex);
	int idx = -1;
	for (int i = 0; i < capture_frame_queue_length; i++) {
		if (capture_frame_queue[i].frame == frame) {
			idx = i;
			break;
		}
	}
	if (idx < 0) {
		trace("Frame not found in queue\n");
		pthread_mutex_unlock(&capture_frame_queue_mutex);
		return idx;
	}
	for (int i = idx; i < capture_frame_queue_length - 1; i++) {
		capture_frame_queue[i] = capture_frame_queue[i + 1];
	}
	capture_frame_queue_length--;
	pthread_mutex_unlock(&capture_frame_queue_mutex);
	return idx;
}

int capture_frame(struct gamescope_frame **out_frame) {
	pthread_mutex_lock(&instance_mutex);
	if (instance.state != INSTANCE_INITIALIZED) {
		int ret = instance.state == INSTANCE_ERROR ? EIO : ENOTCONN;
		pthread_mutex_unlock(&instance_mutex);
		trace("Capture system not initialized\n");
		return ret;
	}
	pthread_mutex_unlock(&instance_mutex);
	if (out_frame == NULL) {
		trace("Output frame pointer is NULL\n");
		return EINVAL;
	}
	pthread_mutex_lock(&capture_frame_queue_mutex);
	int frame_idx = atomic_fetch_add(&frame_index, 1);
	struct timespec start_ts;
	if (capture_frame_queue_length >= sizeof(capture_frame_queue) / sizeof(capture_frame_queue[0])) {
		pthread_mutex_unlock(&capture_frame_queue_mutex);
		trace("Capture frame queue is full\n");
		return EBUSY;
	}
	pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
	pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
	struct capture_frame_buffer *buffer = &capture_frame_queue[capture_frame_queue_length++];
	buffer->mutex = &mutex;
	buffer->cond = &cond;
	*out_frame = NULL;
	buffer->frame = out_frame;
	trace("Requesting frame #%d, pos: %d\n", frame_idx, capture_frame_queue_length - 1);
	clock_gettime(CLOCK_REALTIME, &start_ts);
	pthread_mutex_unlock(&capture_frame_queue_mutex);
	pthread_mutex_lock(&mutex);
	int stub_frame = 0;
	int timed_out = 0;
	while (*out_frame == NULL) {
		struct timespec timeout_ts = start_ts;
		timeout_ts.tv_nsec += 35000000;
		if (timeout_ts.tv_nsec >= 1000000000) {
			timeout_ts.tv_sec += 1;
			timeout_ts.tv_nsec -= 1000000000;
		}
		if (pthread_cond_timedwait(&cond, &mutex, &timeout_ts) == ETIMEDOUT) {
			pthread_mutex_unlock(&mutex);
			timed_out = 1;
			trace("Timed out waiting for frame data\n");
			if (capture_frame_queue_remove(out_frame) >= 0) {
				trace("Removed frame #%d from queue\n", frame_idx);
			}
			if (*out_frame == NULL) {
				struct gamescope_frame *stub_frame_ptr = NULL;
				pthread_mutex_lock(&latest_frame_mutex);
				if (latest_frame) {
					stub_frame_ptr = capture_frame_ref(latest_frame);
				}
				pthread_mutex_unlock(&latest_frame_mutex);
				if (stub_frame_ptr) {
					stub_frame = 1;
					*out_frame = stub_frame_ptr;
				} else {
					stub_frame = 2;
					stub_frame_ptr = capture_frame_create();
					if (stub_frame_ptr) {
						pthread_mutex_lock(&instance_mutex);
						int width = instance.size.width > 0 ? instance.size.width : DEFAULT_WIDTH;
						int height = instance.size.height > 0 ? instance.size.height : DEFAULT_HEIGHT;
						pthread_mutex_unlock(&instance_mutex);
						stub_frame_ptr->data = malloc(width * height * 4);
						if (stub_frame_ptr->data) {
							memset(stub_frame_ptr->data, 0, width * height * 4);
							stub_frame_ptr->size = width * height * 4;
							stub_frame_ptr->width = width;
							stub_frame_ptr->height = height;
							*out_frame = stub_frame_ptr;
						} else {
							capture_frame_unref(stub_frame_ptr);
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
	if (trace_enabled) {
		struct timespec end_ts;
		clock_gettime(CLOCK_REALTIME, &end_ts);
		double elapsed_ms = (end_ts.tv_sec - start_ts.tv_sec) * 1000.0 + (end_ts.tv_nsec - start_ts.tv_nsec) / 1000000.0;
		trace("Captured frame #%d: %dx%d (%zd bytes) in %.2f ms %s\n", frame_idx, (*out_frame)->width, (*out_frame)->height,
					(*out_frame)->size, elapsed_ms,
					stub_frame == 1 ? "(stub latest frame)" : (stub_frame == 2 ? "(stub blank frame)" : ""));
	}
	return 0;
}

int capture_deinit() {
	pthread_mutex_lock(&instance_mutex);
	if (instance.state != INSTANCE_INITIALIZED) {
		pthread_mutex_unlock(&instance_mutex);
		trace("Invalid capture instance\n");
		return EINVAL;
	}
	instance.state = INSTANCE_DEINITIALIZING;
	pthread_mutex_unlock(&instance_mutex);
	pw_main_loop_quit(instance.loop);
	pthread_mutex_lock(&capture_frame_queue_mutex);
	capture_frame_queue_length = 0;
	pthread_mutex_unlock(&capture_frame_queue_mutex);
	pthread_mutex_lock(&latest_frame_mutex);
	if (latest_frame) {
		capture_frame_unref(latest_frame);
		latest_frame = NULL;
	}
	pthread_mutex_unlock(&latest_frame_mutex);
	pthread_join(instance.thread, NULL);
	pthread_mutex_lock(&instance_mutex);
	instance.state = INSTANCE_UNINITIALIZED;
	pthread_mutex_unlock(&instance_mutex);
	return 0;
}
