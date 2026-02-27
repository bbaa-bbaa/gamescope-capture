/**
 * @file gamescope-capture.h
 * @brief Gamescope capture library header
 *
 * This library provides functionality to capture frames from Gamescope using PipeWire.
 * It creates a background thread that continuously captures frames and
 * makes them available through a queue-based API.
 */

#ifndef CAPTURE_H
#define CAPTURE_H

#include <pthread.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct gamescope_capture gamescope_capture_t;

struct gamescope_frame_ref;

struct gamescope_frame {
	void *data;											 ///< Pointer to the frame data
	int width;											 ///< Width of the frame in pixels
	int height;											 ///< Height of the frame in pixels
	size_t size;										 ///< Size of the frame data in bytes
	struct gamescope_frame_ref *ref; ///< frame reference counter
};

/**
 * @brief Initialize a capture instance and start its capture thread
 * @param pw_target_object PipeWire target object name, defaults to "gamescope" when NULL/empty
 *
 * @return capture handle on success, NULL on failure
 *
 * @note The created thread is automatically detached
 * @note This function must be called before any calls to gamescope_capture_frame()
 *
 * @see gamescope_capture_frame()
 */
gamescope_capture_t *gamescope_capture_new(const char *pw_target_object);

/**
 * @brief Capture a single frame from the video stream
 *
 * This function requests a frame from the capture thread. It blocks until a frame
 * is available or a timeout occurs.
 *
 * If a new frame is not available within the timeout period (approx. 35ms),
 * this function may return a reference to the latest successfully captured frame
 * or a blank frame to ensure the caller is not blocked indefinitely.
 *
 * The returned frame data is reference-counted and must be released by the caller
 * using gamescope_capture_frame_unref().
 *
 * The frame format is BGRx (Blue-Green-Red with padding byte, 4 bytes per pixel).
 *
 * @param out_frame Pointer to a gamescope_frame pointer that will be updated to point
 *                  to the captured frame. Must not be NULL.
 *
 * @warning The caller must call gamescope_capture_frame_unref() to free the frame after use
 *
 * @return 0 on success.
 * @return Positive error code (errno) on failure:
 *         - EINVAL: out_frame is NULL
 *         - EIO/ENOTCONN: Capture system not initialized or in error state
 *         - EBUSY: Capture queue is full
 *
 * @note Multiple threads can call this function simultaneously.
 *
 * @warning The caller must call gamescope_capture_frame_unref() to release the frame after use.
 */
int gamescope_capture_frame(gamescope_capture_t *capture, struct gamescope_frame **out_frame);

/**
 * @brief Release a reference to a captured frame
 *
 * This function decrements the reference count of the given frame.
 * If the reference count reaches zero, the frame data and structure are freed.
 *
 * @param frame Pointer to the gamescope_frame to release. If NULL, no action is taken.
 */
void gamescope_capture_frame_unref(struct gamescope_frame *frame);

/**
 * @brief Deinitialize the capture system and stop the capture thread
 *
 * This function signals the capture thread to stop, waits for it to exit,
 * and cleans up all resources (PipeWire connection, memory, etc.).
 *
 * @return 0 on success.
 * @return EINVAL if the capture system was not initialized.
 *
 * @note This function will block until the capture thread has finished
 * @note After calling this function, no further calls to gamescope_capture_frame() should be made
 */
int gamescope_capture_destory(gamescope_capture_t *capture);

#ifdef __cplusplus
}
#endif

#endif /* CAPTURE_H */
