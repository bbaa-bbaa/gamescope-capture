// AI DISCLOSURE NOTICE
// Written by Gemini 3 Pro with GitHub Copilot

#include "gamescope-capture.h"
#include <MagickWand/MagickWand.h>
#include <getopt.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#define BILLION 1000000000L

static volatile sig_atomic_t g_exit_requested = 0;

static void handle_termination_signal(int signal_number) {
	(void)signal_number;
	g_exit_requested = 1;
}

static int install_signal_handlers(void) {
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = handle_termination_signal;
	sigemptyset(&sa.sa_mask);

	if (sigaction(SIGINT, &sa, NULL) != 0) {
		return -1;
	}
	if (sigaction(SIGTERM, &sa, NULL) != 0) {
		return -1;
	}
	return 0;
}

static void print_usage(const char *prog_name) {
	fprintf(stderr, "Usage: %s [options]\n", prog_name);
	fprintf(stderr, "Options:\n");
	fprintf(stderr, "  -f <fps>    Limit maximum FPS (default: no limit)\n");
	fprintf(stderr, "  -w <width>  Resize width (default: original)\n");
	fprintf(stderr, "  -h <height> Resize height (default: original)\n");
	fprintf(stderr, "  -r          Keep aspect ratio when resizing (default: off)\n");
	fprintf(stderr, "  -help       Show this help message\n");
}

int main(int argc, char *argv[]) {
	int opt;
	int target_fps = 0;
	int target_width = 0;
	int target_height = 0;
	int keep_aspect = 0;

	while ((opt = getopt(argc, argv, "f:w:h:r")) != -1) {
		switch (opt) {
			case 'f':
				target_fps = atoi(optarg);
				break;
			case 'w':
				target_width = atoi(optarg);
				break;
			case 'h':
				target_height = atoi(optarg);
				break;
			case 'r':
				keep_aspect = 1;
				break;
			default:
				print_usage(argv[0]);
				return 1;
		}
	}

	if (install_signal_handlers() != 0) {
		fprintf(stderr, "Failed to install signal handlers\n");
		return 1;
	}

	// Initialize MagickWand
	MagickWandGenesis();
	MagickWand *wand = NewMagickWand();

	// Initialize capture
	// We pass 0, NULL to avoid PipeWire parsing our arguments
	gamescope_capture_t *capture = gamescope_capture_new("gamescope");
	if (capture == NULL) {
		fprintf(stderr, "Failed to initialize capture\n");
		return -1;
	}

	struct timespec last_frame_time;
	clock_gettime(CLOCK_MONOTONIC, &last_frame_time);

	printf("\033[?25l"); // Hide cursor

	while (!g_exit_requested) {
		struct gamescope_frame *frame;

		// FPS Limiting
		if (target_fps > 0) {
			struct timespec current_time;
			clock_gettime(CLOCK_MONOTONIC, &current_time);

			double elapsed = (current_time.tv_sec - last_frame_time.tv_sec) +
											 (current_time.tv_nsec - last_frame_time.tv_nsec) / (double)BILLION;

			double target_frame_time = 1.0 / target_fps;
			if (elapsed < target_frame_time) {
				double sleep_time = target_frame_time - elapsed;
				struct timespec req = {.tv_sec = (time_t)sleep_time,
															 .tv_nsec = (long)((sleep_time - (time_t)sleep_time) * BILLION)};
				nanosleep(&req, NULL);
			}
			clock_gettime(CLOCK_MONOTONIC, &last_frame_time);
		}

		if (gamescope_capture_frame(capture, &frame) == 0) {
			// Import pixels
			// Frame format is BGRx (4 bytes per pixel)
			// We use "BGRP" map where P is pad.
			MagickBooleanType status =
				MagickConstituteImage(wand, frame->width, frame->height, "BGRP", CharPixel, frame->data);

			if (status == MagickFalse) {
				fprintf(stderr, "Failed to constitute image\n");
				gamescope_capture_frame_unref(frame);
				continue;
			}

			// Resize if requested
			if (target_width > 0 || target_height > 0) {
				int w = target_width > 0 ? target_width : frame->width;
				int h = target_height > 0 ? target_height : frame->height;

				if (keep_aspect) {
					// MagickResizeImage with aspect ratio preservation is handled by passing 0 for one dim?
					// Or we calculate it manually.
					// Actually MagickScaleImage or MagickResizeImage usually just resizes to exact dims.
					// To keep aspect, we can use MagickThumbnailImage or calculate dims.
					// Let's just use MagickThumbnailImage which is often faster and can preserve aspect if we fit into box?
					// No, let's just calculate simple aspect ratio if one is missing.
					if (target_width > 0 && target_height == 0) {
						h = (int)((double)frame->height * ((double)w / frame->width));
					} else if (target_height > 0 && target_width == 0) {
						w = (int)((double)frame->width * ((double)h / frame->height));
					}
				}
				// Use TriangleFilter for better performance than Lanczos
				MagickResizeImage(wand, w, h, TriangleFilter);
			}

			// Set format to sixel
			MagickSetImageFormat(wand, "sixel");

			// Get blob
			size_t length;
			unsigned char *blob = MagickGetImageBlob(wand, &length);

			if (blob) {
				static int initialized_space = 0;
				if (!initialized_space) {
					// Get current image dimensions
					size_t current_h = MagickGetImageHeight(wand);

					struct winsize ws;
					int rows = 0;
					if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_ypixel > 0 && ws.ws_row > 0) {
						double cell_h = (double)ws.ws_ypixel / ws.ws_row;
						rows = (int)ceil((double)current_h / cell_h);
					} else {
						// Fallback: assume a small cell height to be safe (e.g. 14 pixels)
						rows = (int)ceil((double)current_h / 14.0);
					}

					// Print newlines to ensure space exists at the bottom
					// This prevents the image output from triggering a scroll, which would break cursor restoration
					for (int i = 0; i < rows; i++)
						printf("\n");

					// Move cursor back up to the start of the image area
					printf("\033[%dA", rows);

					// Save this position as the top-left of our frame
					printf("\0337");

					initialized_space = 1;
				}

				// Restore cursor position to top-left of the frame
				printf("\0338");
				fwrite(blob, 1, length, stdout);
				fflush(stdout);
				MagickRelinquishMemory(blob);
			}

			// Clear wand for next frame (removes the image but keeps settings)
			// Actually we want to remove the image from the wand stack.
			ClearMagickWand(wand); // Or MagickRemoveImage(wand);

			gamescope_capture_frame_unref(frame);
		} else {
			// No frame available or error, small sleep to avoid busy loop if queue empty
			if (g_exit_requested) {
				break;
			}
			usleep(1000);
		}
	}

	printf("\033[?25h"); // Show cursor
	gamescope_capture_destory(capture);
	DestroyMagickWand(wand);
	MagickWandTerminus();

	return 0;
}
