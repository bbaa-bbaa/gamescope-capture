/**
 * @file capture.h
 * @brief Gamescope capture library header
 *
 * This library provides functionality to capture frames from Gamescope using GStreamer
 * and PipeWire. It creates a background thread that continuously captures frames and
 * makes them available through a queue-based API.
 */

#ifndef CAPTURE_H
#define CAPTURE_H

#include <pthread.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

struct gamescope_frame_ref;

struct gamescope_frame {
	void *data;											 ///< Pointer to the frame data
	int width;											 ///< Width of the frame in pixels
	int height;											 ///< Height of the frame in pixels
	size_t size;										 ///< Size of the frame data in bytes
	struct gamescope_frame_ref *ref; ///< frame reference counter
};

/**
 * @brief Initialize the capture system and start the capture thread
 *
 * This function initializes the GStreamer subsystem and creates a background thread
 * that will continuously capture frames from Gamescope using PipeWire. The thread
 * will run independently and frames can be retrieved using capture_frame().
 *
 * @param argc Number of command line arguments (passed to gst_init)
 * @param argv Array of command line arguments (passed to gst_init)
 *
 * @return 0 on success, -1 on failure
 *
 * @note The created thread is automatically detached
 * @note This function must be called before any calls to capture_frame()
 *
 * @see capture_frame()
 */
int capture_init(int argc, char *argv[]);

/**
 * @brief Capture a single frame from the video stream
 *
 * This function blocks until a new frame is available from the capture thread.
 * The frame data is allocated dynamically and must be freed by the caller.
 * The frame format is BGRx (Blue-Green-Red with padding byte).
 *
 * @param out_frame Pointer to a gamescope_frame structure that will be filled with the captured frame data
 *
 * @return 0 on success, -1 on failure
 *
 * @note This function will block until a frame is available
 * @note The returned frame data must be freed by the caller using free()
 * @note If the capture queue is full, this function will return 0
 * @note Multiple threads can call this function simultaneously
 *
 * @warning The caller must call free() on the returned frame data to avoid memory leaks
 *
 */
int capture_frame(struct gamescope_frame **out_frame);

/**
 * @brief Free the resources associated with a captured frame
 *
 * This function frees the memory allocated for the frame data and resets the frame structure.
 * It should be called after processing a frame to avoid memory leaks.
 *
 * @param frame Pointer to the gamescope_frame structure to free
 *
 */
void capture_frame_unref(struct gamescope_frame *frame);

/**
 * @brief Deinitialize the capture system and stop the capture thread
 *
 * This function stops the capture thread and cleans up any resources used by the
 * capture system. It should be called before the program exits to ensure proper cleanup.
 *
 * @return 0 on success, -1 if the capture system was not initialized
 *
 * @note This function will block until the capture thread has finished
 * @note After calling this function, no further calls to capture_frame() should be made
 */
int capture_deinit();

#ifdef __cplusplus
}
#endif

#endif /* CAPTURE_H */
