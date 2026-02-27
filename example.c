
#include <pthread.h>
#include <stdio.h>

#include "gamescope-capture.h"

int main(int argc, char *argv[]) {
	(const void)argc;
	(const void)argv;
	gamescope_capture_t *capture = gamescope_capture_new("gamescope");
	if (capture == NULL) {
		fprintf(stderr, "Failed to initialize capture\n");
		return -1;
	}
	int index = 0;
	// Keep the main thread alive to allow the capture thread to run
	while (1) {
		int c = getchar();
		struct gamescope_frame *frame;
		printf("Waiting for frame...\n");
		struct timespec start_ts;
		clock_gettime(CLOCK_MONOTONIC, &start_ts);
		if (!gamescope_capture_frame(capture, &frame)) {
			printf("Captured frame of size: %zu bytes\n", frame->size);
			printf("Width: %d, Height: %d\n", frame->width, frame->height);
			struct timespec end_ts;
			clock_gettime(CLOCK_MONOTONIC, &end_ts);
			double elapsed_time =
				(double)(end_ts.tv_sec - start_ts.tv_sec) + (double)(end_ts.tv_nsec - start_ts.tv_nsec) / 1e9;
			printf("Elapsed time: %.3f seconds\n", elapsed_time);
			char filename[256];
			snprintf(filename, sizeof(filename), "frame_%d.bgrx", index++);
			FILE *file = fopen(filename, "wb");
			if (file) {
				fwrite(frame->data, 1, frame->size, file);
				fclose(file);
				printf("Saved frame to %s\n", filename);
			} else {
				fprintf(stderr, "Failed to save frame to file\n");
			}
			gamescope_capture_frame_unref(frame);
		} else {
			fprintf(stderr, "Failed to capture frame\n");
		}
		if (c == 'q' || c == 'Q') {
			break; // Exit on 'q' or 'Q'
		}
	}
	gamescope_capture_destory(capture);
	printf("Capture deinitialized\n");
	return 0;
}
