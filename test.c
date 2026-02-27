
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "gamescope-capture.h"

#define CONCURRENT_THREADS 4
#define MAX_FRAMES 1024
atomic_int frame_index = 0;
static gamescope_capture_t *g_capture = NULL;

void *test_thread(void *arg) {
	int thread_id = (long)arg;
	srand(time(NULL));
	while (1) {
		int index = atomic_fetch_add(&frame_index, 1);
		if (index >= MAX_FRAMES) {
			printf("[Thread #%d/Frame #%d] Reached maximum frame limit, exiting...\n", thread_id, index);
			break;
		}
		usleep(rand() % 35000);
		struct gamescope_frame *frame;
		printf("[Thread #%d/Frame #%d] Waiting for frame...\n", thread_id, index);
		struct timespec start_ts;
		clock_gettime(CLOCK_MONOTONIC, &start_ts);
		if (!gamescope_capture_frame(g_capture, &frame)) {
			printf("[Thread #%d/Frame #%d] Captured frame of size: %zu bytes\n", thread_id, index, frame->size);
			printf("[Thread #%d/Frame #%d] Width: %d, Height: %d\n", thread_id, index, frame->width, frame->height);
			struct timespec end_ts;
			clock_gettime(CLOCK_MONOTONIC, &end_ts);
			double elapsed_time =
				(double)(end_ts.tv_sec - start_ts.tv_sec) + (double)(end_ts.tv_nsec - start_ts.tv_nsec) / 1e9;
			printf("[Thread #%d/Frame #%d] Elapsed time: %.3f seconds\n", thread_id, index, elapsed_time);
			gamescope_capture_frame_unref(frame);
		} else {
			fprintf(stderr, "Failed to capture frame\n");
		}
	}
	return NULL;
}

int main(int argc, char *argv[]) {
	pthread_t threads[CONCURRENT_THREADS];
	(const void)argc;
	(const void)argv;
	g_capture = gamescope_capture_new("gamescope");
	if (g_capture == NULL) {
		fprintf(stderr, "Failed to initialize capture\n");
		return -1;
	}
	srand(time(NULL));
	for (int i = 0; i < CONCURRENT_THREADS; i++) {
		if (pthread_create(&threads[i], NULL, test_thread, (void *)(intptr_t)i) != 0) {
			fprintf(stderr, "Failed to create thread %d\n", i);
			return -1;
		}
		char thread_name[32];
		snprintf(thread_name, sizeof(thread_name), "Capture-%d", i);
		pthread_setname_np(threads[i], thread_name);
		printf("Thread #%d created\n", i);
		usleep(rand() % 1'000'000);
	}
	for (int i = 0; i < CONCURRENT_THREADS; i++) {
		pthread_join(threads[i], NULL);
		printf("Thread #%d joined\n", i);
	}
	gamescope_capture_destory(g_capture);
	g_capture = NULL;
	printf("Capture deinitialized\n");
	return 0;
}
