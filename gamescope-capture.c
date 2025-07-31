#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <gst/app/gstappsink.h>
#include <gst/gst.h>
#include <pthread.h>
#include <sys/prctl.h>
#include <time.h>
#include <unistd.h>

#include "gamescope-capture.h"
#include "glib.h"
#include "gst/gststructure.h"

struct capture_frame_buffer {
	pthread_mutex_t *mutex;
	pthread_cond_t *cond;
	int index;
	struct gamescope_frame *frame;
};

static struct capture_instance {
	int initialized;
	pthread_t thread;
	GMainLoop *loop;
} instance;

static struct capture_frame_buffer capture_frame_queue[16];
static int capture_frame_queue_length = 0;
static pthread_mutex_t capture_frame_queue_mutex = PTHREAD_MUTEX_INITIALIZER;

static int width = 1280;
static int height = 720;
static int trace_enabled = 0;
static atomic_int frame_index = 0;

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

static GstFlowReturn receive_frame(GstAppSink *appsink, gpointer user_data) {
	GstSample *sample = gst_app_sink_pull_sample(appsink);
	if (!sample)
		return GST_FLOW_ERROR;

	GstBuffer *buffer = gst_sample_get_buffer(sample);
	GstCaps *caps = gst_sample_get_caps(sample);
	if (!buffer || !caps) {
		gst_sample_unref(sample);
		return GST_FLOW_ERROR;
	}
	GstMapInfo map;
	if (gst_buffer_map(buffer, &map, GST_MAP_READ)) {
		GstStructure *s = gst_caps_get_structure(caps, 0);
		gst_structure_get_int(s, "width", &width);
		gst_structure_get_int(s, "height", &height);
		pthread_mutex_lock(&capture_frame_queue_mutex);
		for (int i = 0; i < capture_frame_queue_length; i++) {
			if (capture_frame_queue[i].frame != NULL && capture_frame_queue[i].frame->data == NULL) {
				capture_frame_queue[i].frame->data = malloc(map.size);
				if (capture_frame_queue[i].frame->data == NULL) {
					trace("Failed to allocate memory for frame data\n");
					break;
				}
				capture_frame_queue[i].frame->size = map.size;
				capture_frame_queue[i].frame->width = width;
				capture_frame_queue[i].frame->height = height;
				memcpy(capture_frame_queue[i].frame->data, map.data, map.size);
				trace("[CaptureThread] Captured frame #%d: %dx%d (%zd bytes), pos:%d\n", capture_frame_queue[i].index, width,
							height, map.size, i);
				pthread_mutex_lock(capture_frame_queue[i].mutex);
				pthread_cond_signal(capture_frame_queue[i].cond);
				pthread_mutex_unlock(capture_frame_queue[i].mutex);
			}
		}
		capture_frame_queue_length = 0;
		pthread_mutex_unlock(&capture_frame_queue_mutex);
		gst_buffer_unmap(buffer, &map);
	}

	gst_sample_unref(sample);
	return GST_FLOW_OK;
}

struct capture_thread_arg {
	pthread_mutex_t *mutex;
	pthread_cond_t *cond;
};

static void capture_thread(void *arg) {
	struct capture_thread_arg *thread_arg = (struct capture_thread_arg *)arg;
	prctl(PR_SET_NAME, "capture_thread", 0, 0, 0);
	GError *error = NULL;
	GstElement *pipeline =
		gst_parse_launch("pipewiresrc name=gamescope ! video/x-raw,format=BGRx ! appsink name=sink", &error);
	if (error) {
		trace("Failed to create pipeline: %s\n", error->message);
		g_error_free(error);
		instance.initialized = -1;
		pthread_mutex_lock(thread_arg->mutex);
		pthread_cond_signal(thread_arg->cond);
		pthread_mutex_unlock(thread_arg->mutex);
		return;
	}

	GstElement *appsink = gst_bin_get_by_name(GST_BIN(pipeline), "sink");
	gst_app_sink_set_emit_signals((GstAppSink *)appsink, TRUE);
	gst_app_sink_set_drop((GstAppSink *)appsink, TRUE);
	gst_app_sink_set_max_buffers((GstAppSink *)appsink, 1);
	g_signal_connect(appsink, "new-sample", G_CALLBACK(receive_frame), NULL);

	gst_element_set_state(pipeline, GST_STATE_PLAYING);

	instance.loop = g_main_loop_new(NULL, FALSE);
	instance.initialized = 1;
	pthread_mutex_lock(thread_arg->mutex);
	pthread_cond_signal(thread_arg->cond);
	pthread_mutex_unlock(thread_arg->mutex);
	g_main_loop_run(instance.loop);
	gst_element_set_state(pipeline, GST_STATE_NULL);
	gst_object_unref(appsink);
	gst_object_unref(pipeline);
	g_main_loop_unref(instance.loop);
}

int capture_init(int argc, char *argv[]) {
	char *env = getenv("GAMESCOPE_CAPTURE_TRACE");
	if (env && strcmp(env, "1") == 0) {
		trace_enabled = 1;
	}
	gst_init(&argc, &argv);
	pthread_attr_t attr;
	pthread_attr_init(&attr);
	pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
	pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
	struct capture_thread_arg thread_arg = {
		.mutex = &mutex,
		.cond = &cond,
	};
	if (pthread_create(&instance.thread, &attr, (void *(*)(void *))capture_thread, &thread_arg) != 0) {
		trace("Failed to create capture thread\n");
		return -1;
	}
	pthread_detach(instance.thread);
	pthread_mutex_lock(&mutex);
	while (!instance.initialized) {
		pthread_cond_wait(&cond, &mutex);
		if (instance.initialized < 0) {
			trace("Capture initialization failed\n");
			pthread_mutex_unlock(&mutex);
			return -1;
		}
	}
	pthread_mutex_unlock(&mutex);
	return 0;
}

static int capture_frame_queue_remove(struct gamescope_frame *frame) {
	pthread_mutex_lock(&capture_frame_queue_mutex);
	int idx = -1;
	int findex = 0;
	for (int i = 0; i < capture_frame_queue_length; i++) {
		if (capture_frame_queue[i].frame == frame) {
			idx = i;
			findex = capture_frame_queue[i].index;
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
	trace("Removed frame #%d from queue, pos: %d\n", findex, idx);
	pthread_mutex_unlock(&capture_frame_queue_mutex);
	return idx;
}

int capture_frame(struct gamescope_frame *out_frame) {
	if (capture_frame_queue_length >= sizeof(capture_frame_queue) / sizeof(capture_frame_queue[0])) {
		trace("Capture frame queue is full\n");
		return EBUSY;
	}
	if (!instance.initialized) {
		trace("Capture system not initialized\n");
		return ENOTCONN;
	}
	if (out_frame == NULL) {
		trace("Output frame pointer is NULL\n");
		return EINVAL;
	}
	int findex = atomic_fetch_add(&frame_index, 1);
	struct timespec start_ts;
	pthread_mutex_lock(&capture_frame_queue_mutex);
	pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
	pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
	struct capture_frame_buffer *buffer = &capture_frame_queue[capture_frame_queue_length++];
	buffer->mutex = &mutex;
	buffer->cond = &cond;
	buffer->index = findex;
	buffer->frame = out_frame;
	buffer->frame->data = NULL;
	trace("Requesting frame #%d, pos: %d\n", findex, capture_frame_queue_length - 1);
	clock_gettime(CLOCK_REALTIME, &start_ts);
	pthread_mutex_unlock(&capture_frame_queue_mutex);
	pthread_mutex_lock(&mutex);
	while (buffer->frame->data == NULL) {
		struct timespec timeout_ts = start_ts;
		timeout_ts.tv_nsec += 30000000;
		if (timeout_ts.tv_nsec >= 1000000000) {
			timeout_ts.tv_sec += 1;
			timeout_ts.tv_nsec -= 1000000000;
		}
		if (pthread_cond_timedwait(&cond, &mutex, &timeout_ts) == ETIMEDOUT) {
			pthread_mutex_unlock(&mutex);
			trace("Timed out waiting for frame data\n");
			capture_frame_queue_remove(out_frame);
			if (out_frame->data == NULL) {
				out_frame->data = malloc(width * height * 4); // Allocate a default size
				if (out_frame->data == NULL) {
					trace("Failed to allocate memory for frame data\n");
				}
				memset(buffer->frame->data, 0, width * height * 4);
				out_frame->size = width * height * 4; // Default size
				out_frame->width = width;
				out_frame->height = height;
			}
			goto exit;
			break;
		}
	}
	pthread_mutex_unlock(&mutex);
exit:
	if (trace_enabled) {
		struct timespec end_ts;
		clock_gettime(CLOCK_REALTIME, &end_ts);
		double elapsed_ms = (end_ts.tv_sec - start_ts.tv_sec) * 1000.0 + (end_ts.tv_nsec - start_ts.tv_nsec) / 1000000.0;
		trace("Captured frame #%d: %dx%d (%zd bytes) in %.2f ms\n", findex, out_frame->width, out_frame->height,
					out_frame->size, elapsed_ms);
	}
	return 0;
}

void capture_frame_free(struct gamescope_frame *frame) {
	if (frame && frame->data != NULL) {
		free(frame->data);
		frame->data = NULL;
		frame->size = 0;
		frame->width = 0;
		frame->height = 0;
	}
}

int capture_deinit() {
	if (!instance.initialized) {
		trace("Invalid capture instance\n");
		return 0;
	}
	g_main_loop_quit(instance.loop);
	pthread_join(instance.thread, NULL);
	for (int i = 0; i < capture_frame_queue_length; i++) {
		if (capture_frame_queue[i].frame != NULL) {
			capture_frame_free(capture_frame_queue[i].frame);
		}
	}
	capture_frame_queue_length = 0;
	return 0;
}