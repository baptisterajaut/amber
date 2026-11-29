/***

    Olive - Non-Linear Video Editor
    Copyright (C) 2019  Olive Team

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this program.  If not, see <http://www.gnu.org/licenses/>.

***/

#ifndef CACHER_H
#define CACHER_H

#ifndef STDC_FORMAT_MACROS
#define STDC_FORMAT_MACROS 1
#endif
#include <cinttypes>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/hwcontext.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

#include <QMutex>
#include <QThread>
#include <QVector>
#include <QWaitCondition>
#include <atomic>
#include <memory>

#include "rendering/clipqueue.h"

class Clip;
class Footage;
struct FootageStream;

/**
 * @brief The Cacher class
 *
 * For footage clips - usually the majority of clips - decoding can be strenuous on CPU and inconsistent in timing. As
 * a result, we keep a memory cache of upcoming frames that we fill in a background thread so they can be retrieved from
 * a rendering thread later. This class is the background thread filling up a clip's frame cache (also called a "queue"
 * since video files are usually stored with frames in linear chronological order). It involves decoding routines to
 * retrieve raw frames from the file (using libavformat/libavcodec), conversion routines to conform the raw frames to
 * RGBA/S16LE for the rest of the workflow (using libavfilter/libswscale/libswresample), and memory handling routines
 * for keeping the cache within limits defined by the user (see Config::upcoming_queue_type).
 *
 * Generally the Cacher workflow starts by calling Open() which will start the thread, open a file handle, and create a
 * decoding instance. Open() is usually called directly from the parent Clip's Clip::Open() and thus expects the
 * Clip::state_change_lock to be locked. It will unlock it when it's finished opening and is ready to start caching,
 * meaning Clip::state_change_lock can be used to synchronize threads.
 *
 * ---
 *
 * **For video:**
 *
 * After the Cacher has finished opening, request a frame by calling Cache(). Cache() will tell the Cacher
 * information about the current playback state, most importantly the current place in time according to the Sequence's
 * playhead. Cache() determines whether the requested frame is already in the queue, and then signals the Cacher thread
 * to cache ahead if there's room in the queue (and also remove old frames that are no longer necessary). To retrieve
 * the requested frame, call Retrieve().
 *
 * If Cache() found the frame already in the queue, Retrieve() will return immediately with this frame. Otherwise
 * Retrieve() may block while the cacher retrieves it. Therefore it is recommended never to call Retrieve() from
 * the main thread. Retrieve() may also return `nullptr` if there was an issue, e.g. the cacher failed to retrieve
 * the frame.
 *
 * **For audio:**
 *
 * After the Cacher has finished opening, calling Cache() will handle most of the work. It will decode the audio,
 * convert to the correct sample rate and format, reverse or adjust speed if necessary, and send it to the audio
 * buffer ready to be played by the output device. It is important to continually call Cache() as it doesn't get
 * signalled when more samples are available in the audio buffer. Instead, it'll check every time it's called and
 * fill as much of the buffer as it can.
 *
 * If the user seeks, ResetAudio() must be called to signal the Cacher to interrupt the current audio stream and
 * move somewhere else before continuing.
 *
 * ---
 *
 * Finally, when the Cacher/parent Clip are no longer in use, call Close() to free all memory and file handling
 * allocated for the cacher. You can choose whether to wait for Close() and all of its child processes to complete -
 * e.g. if you need to change something with the Clip or attached Footage that changes how it opens and want to be
 * thread-safe - or let the Close thread finish up on its own.
 *
 * Cacher expects to be multithreaded and all of its public functions are thread-safe.
 */
class Cacher : public QThread {
  Q_OBJECT
 public:
  /**
   * @brief Cacher Constructor
   *
   * Create Cacher object. The thread is not started here. To start it, call Open().
   *
   * @param c
   */
  Cacher(Clip* c);

  /**
   * @brief Compute the effective playback speed (clip speed × footage speed).
   */
  static double getEffectivePlaybackSpeed(Clip* clip);

  /**
   * @brief The main QThread loop
   *
   * Once the thread has started, all Cacher functions will be called from here until the Cacher closes at which point
   * it will close and exit gracefully.
   */
  void run() override;

  /**
   * @brief Open the cacher
   *
   * Starts the thread and all file/decode handlers. Really just sets some default values and starts the thread, which
   * will in turn call OpenWorker() at the start of its functions.
   *
   * Make sure Clip::state_change_lock is LOCKED before calling this function as the opening process will try to unlock
   * it when it's finished (leading to a crash if it's not already locked).
   */
  void Open();

  /**
   * @brief Request a frame to be cached
   *
   * For video, this function is part 1 of the Cache()/Retrieve() workflow. It signals the thread to start caching and
   * provides a few other details about the playback state. For optimization it'll also check the frame queue if it
   * already contains the requested frame and use it if so, potentially speeding up Retrieve() later on. Otherwise
   * it'll interrupt any currently caching operation and signal it to start again.
   * While Retrieve() will block until the correct frame is retrieved, this function will return fairly quickly (either
   * immediately if the frame was found in the queue, or once the cacher has restarted caching if not). This means
   * Cache() can be called from another thread and then that other thread can do other work while the cacher is
   * retrieving the frame, finally calling Retrieve() once the frame is absolutely necessary.
   *
   * For audio, this function will do all the work of signalling the thread to start caching and sending samples to
   * the output audio buffer. It's used in tandem with ResetAudio() when the Timeline header is changed abruptly.
   *
   * @param playhead
   *
   * The current Timeline played position in frames
   *
   * @param scrubbing
   *
   * **TRUE** if the user is currently scrubbing. **FALSE** if not.
   *
   * @param nests
   *
   * A hierarchy of nested sequences, if the playback traversed any to get to this clip.
   *
   * @param playback_speed
   *
   * The current playback speed (controlled by Shuttle Left/Stop/Right)
   *
   * @param nonblocking
   *
   * **TRUE** to fire-and-forget: wake the cacher and return immediately, never block on
   * cacheWaitForResponse. Used by the prefetch path in composite_video_clip when the
   * playhead hasn't reached the clip yet (issue #47): blocking the render thread to wait
   * for an upcoming-clip queue refill produced periodic stutters at every cut on slow
   * iGPU machines (~30-frame cycle = queue drain → blocking refill → drain again).
   *
   * @return
   *
   * **TRUE** if a CacheWorker() run was queued (the export counts these to wait for the audio fills).
   */
  bool Cache(long playhead, bool scrubbing, QVector<Clip*>& nests, int playback_speed,
             bool nonblocking = false);

  /**
   * @brief Retrieve frame requested by Cache()
   *
   * Part 2 of the Cache()/Retrieve() workflow, only used for video. Whichever frame was requested by Cache(), this
   * function will try to retrieve it. In most cases, this function will be pretty quick as the frame will be available
   * immediately from Cache()'s optimization or the cacher thread will be close to retrieving the correct frame anyway.
   * However it does block for however long it takes to retrieve the correct frame (if the cacher is running) so it's
   * not recommended to call this from any main/GUI thread.
   *
   * @return
   *
   * The frame requested by Cache(), or `nullptr` if there was an error (e.g. the cacher wasn't running and no frame was
   * available).
   */
  AVFrame* Retrieve();

  /**
   * @brief Close the cacher and free any allocated memory
   *
   * When the Cacher thread is no longer needed, Close() should be called in order to free system resources. This will
   * signal the thread to exit gracefully, but will not delete the thread object since the cacher may need to be
   * re-opened later by Open().
   *
   * @param wait_for_finish
   *
   * **TRUE** if this function should block the calling thread until the Clip has finished closing. Often necessary if
   * the Clip is being closed specifically to make changes to it.
   */
  void Close(bool wait_for_finish);

  /**
   * @brief Interrupt and reset audio state
   *
   * Used in tandem with Cache(), only for audio clips. Cache() will decode and send audio continually as it's
   * repeatedly called. If the audio stream needs to be interrupted and moved somewhere else for any reason
   * (e.g. the user seeked somewhere else), then it's necessary to call ResetAudio() to signal the cacher to
   * seek to the next place indicated by Cache().
   */
  void ResetAudio();

  /**
   * @brief Retrieve current media width
   *
   * In some situations, the actual media we're using may be a different resolution to how we're treating it (e.g.
   * lower resolution proxies). While most functions will happily treat the media as its original resolution, some
   * processes will need the absolute resolution from the file which can be acquired here.
   *
   * Only call after the thread has been opened by Open().
   *
   * @return
   *
   * The true width of the current video file, as decoded frames come out: turned by a quarter-turn display rotation.
   */
  int media_width();

  /**
   * @brief Width of the file's coded frames, before any display rotation
   */
  int coded_width();

  /**
   * @brief Retrieve current media height
   *
   * See media_width().
   *
   * Only call after the thread has been opened by Open().
   *
   * @return
   *
   * The true height of the current video file.
   */
  int media_height();

  /**
   * @brief Retrieve media time base
   *
   * For some timing operations, it's necessary to use the source media's timebase. Similar to media_width() and
   * media_height(), we need the accurate timebase from the file as a proxy's timebase may or may not be the same
   * as the source file.
   *
   * Only call after the thread has been opened by Open().
   *
   * @return
   *
   * The timebase of the file.
   */
  AVRational media_time_base();

  /**
   * @brief Get cacher queue object
   *
   * @return
   *
   * A pointer to the cacher's internal frame queue
   */
  ClipQueue* queue();

 private:
  /**
   * @brief Reference to the parent clip. Set in the constructor and never changed during this object's lifetime.
   */
  Clip* clip;

  /**
   * @brief Frame queue
   *
   * Valid fames are cached into this, which also does memory handling when necessary.
   */
  ClipQueue queue_;

  /**
   * @brief Main wait condition
   *
   * Used with Clip::cache_lock as the main block while the the Cacher thread isn't running. Wake this condition
   * to start caching.
   */
  QWaitCondition wait_cond_;

  /**
   * @brief Main thread wait condition
   *
   * Used with main_thread_lock_ to block Cache() while waiting for a response from the cacher thread.
   */
  QWaitCondition main_thread_wait_;

  /**
   * @brief Main thread mutex
   *
   * Used with main_thread_wait_ to block Cache() while waiting for a response from the cacher thread.
   */
  QMutex main_thread_lock_;

  /**
   * @brief Predicate flag for main_thread_wait_ to prevent lost wakeups.
   *
   * Set to false by Cache() before waiting, set to true by WakeMainThread().
   */
  bool main_thread_woken_{false};

  /**
   * @brief Retrieve() wait condition
   *
   * Used with retrieve_lock_ to block Retrieve() if the cacher hasn't retrieved the correct frame yet.
   */
  QWaitCondition retrieve_wait_;

  /**
   * @brief Retrieve() mutex
   *
   * Used with retrieve_wait_ to block Retrieve() if the cacher hasn't retrieved the correct frame yet.
   */
  QMutex retrieve_lock_;

  /**
   * @brief Set and used by CacheAudioWorker if the decoder receives an EOF.
   *
   * Deprecated. CacheAudioWorker() is functional but probably should be rewritten.
   */
  std::atomic<bool> reached_end;

  /**
   * @brief Current Sequence playhead set by Cache()
   */
  std::atomic<long> playhead_{0};

  /**
   * @brief The playhead_ the running video pass decodes for (passServesRequest())
   */
  long pass_playhead_{0};

  /**
   * @brief The last frame's pts out of the video decoder since the last seek, to place one that comes without any
   */
  int64_t last_raw_video_pts_{AV_NOPTS_VALUE};

  /**
   * @brief Video frames still to skip after a seek while waiting for a keyframe (RetrieveFrameAndProcess())
   */
  int skip_to_keyframe_{0};
  static constexpr int kSeekSkipFrames = 300;

  /**
   * @brief How far past their seek point this clip's video seeks have landed, at most (cacheVideoSeekToTarget())
   */
  int64_t seek_overshoot_{0};

  /**
   * @brief Current Sequence scrubbing state set by Cache()
   */
  bool scrubbing_;

  /**
   * @brief Last audio_scrub_id this cacher contributed to
   *
   * Prevents a cacher from decoding the same scrub grain twice, while still
   * allowing multiple cachers (overlapping clips) to each contribute once per
   * scrub event. Replaces the old global audio_scrub_data_ready gate that
   * blocked all but the first cacher to finish.
   */
  unsigned last_scrub_id_{0};

  /**
   * @brief Current Sequence playback speed set by Cache()
   */
  int playback_speed_;

  /**
   * @brief Current nested Sequence hierarchy set by Cache()
   */
  QVector<Clip*> nests_;

  /**
   * @brief Signal cache to continue operation after one cycle rather than wait for another signal
   *
   * Each cycle of the cacher thread (see run()) will set this to false in the beginning. Each call of Cache() will set
   * this to **TRUE**. If this variable is **TRUE**, the cacher won't wait for another signal before starting the next
   * cache cycle, and will instead just start it.
   *
   * Used if Cache() is called and interrupts the cacher while it's already running so that the cacher will restart
   * itself automatically rather than wait for the next cache signal.
   */
  std::atomic<bool> queued_;

  /**
   * @brief Interrupt the current cache cycle
   *
   * A cache cycle will cache several frames at a time. Since decoding can be strenuous and time consuming, the
   * cycle can be interrupted if it needs to abruptly start caching somewhere else. Best used in tandem with
   * queued_ to automatically start the next cache cycle.
   */
  std::atomic<bool> interrupt_;

  // ffmpeg media handling
  /**
   * @brief FFmpeg format/file context - used for media decoding
   */
  AVFormatContext* formatCtx{nullptr};

  /**
   * @brief FFmpeg decoder context - used for media decoding
   */
  AVCodecContext* codecCtx{nullptr};

  /**
   * @brief FFmpeg hardware device context for GPU-accelerated decoding (nullptr if software)
   */
  AVBufferRef* hw_device_ctx{nullptr};

  /**
   * @brief FFmpeg stream - used for media decoding
   */
  AVStream* stream{nullptr};

  // Clockwise turn the video filter applies (FootageStream::video_rotation), set when it is built
  int rotation_{0};

  /**
   * @brief FFmpeg packet - used for media decoding
   */
  AVPacket* pkt{nullptr};

  /**
   * @brief FFmpeg frame - used for media decoding
   *
   * This is usually used as a raw decoded frame before the RGBA conversion/AVFilter stack. Converted/filtered frames go
   * into Cacher::queue.
   */
  AVFrame* frame_{nullptr};

  /**
   * @brief Retrieved frame reference for Retrieve()
   *
   * If a frame was found by either Cache() or CacheVideoWorker(), it's set here. If no frame is ready yet, this is set
   * to `nullptr`.
   */
  AVFrame* retrieved_frame = nullptr;

  // converters/filters
  /**
   * @brief FFmpeg filter stack
   *
   * Used for conversion from the media's pixel format to RGBA for OpenGL. Also any other FFmpeg filters are implemented
   * here if necessary (e.g. yadif for deinterlacing). GLSL effects are preferred when available since FFmpeg filters
   * aren't always fast enough for realtime playback.
   */
  AVFilterGraph* filter_graph{nullptr};

  /**
   * @brief FFmpeg buffer source
   *
   * Raw decoded frames are added to this for conversion/filtering
   */
  AVFilterContext* buffersrc_ctx{nullptr};

  /**
   * @brief Whether buffersrc parameters have been set from an actual decoded frame
   *
   * Reset to false in openWorkerVideoFilter(). When false, the first frame pushed
   * into buffersrc_ctx will call av_buffersrc_parameters_set() with the frame's
   * actual format/dimensions/SAR so the filter graph reconfigures correctly. This
   * is required for hardware-accelerated decoding paths where the stream codecpar
   * format does not match the post-transfer software pixel format (e.g. VAAPI HEVC
   * landing as NV12 after hwframe transfer while codecpar advertises a hwaccel
   * format).
   */
  bool buffersrc_params_set_{false};

  // Video: the largest pts decoded since the clip opened, and the pts of the media's real last frame once a decode
  // reached EOF (AV_NOPTS_VALUE: not known yet). Only the worker writes them (video_end_pts_ under queue_'s lock),
  // so it reads them freely; any other thread (cacheTryQueueHit()) reads video_end_pts_ under queue_'s lock.
  int64_t latest_decoded_pts_{AV_NOPTS_VALUE};
  int64_t video_end_pts_{AV_NOPTS_VALUE};
  // A target past the media's real end is its last frame
  int64_t clampToVideoEnd(int64_t target_pts) const {
    return (video_end_pts_ != AV_NOPTS_VALUE && target_pts > video_end_pts_) ? video_end_pts_ : target_pts;
  }
  int64_t cacheVideoLastDecodable(int64_t seek_ts);
  int64_t videoTargetPts(long playhead) const;

  /**
   * @brief FFmpeg buffer sink
   *
   * Converted/filtered frames are retrieved from here and sent to Cacher::queue.
   */
  AVFilterContext* buffersink_ctx{nullptr};

  /**
   * @brief FFmpeg codec reference
   */
  const AVCodec* codec{nullptr};

  /**
   * @brief Options set by the cacher for FFmpeg's decoders (settings like multithreading or other optimizations)
   */
  AVDictionary* opts{nullptr};

  // audio playback variables
  /**
   * @brief Internal audio reset variable
   *
   * Set by AudioReset() and read by CacheAudioWorker() when the audio state needs to be interrupted and reset.
   */
  std::atomic<bool> audio_reset_;

  /**
   * @brief Internal reverse target variable
   *
   * Used by CacheAudioWorker() to stitch audio frames together when reversing. Stores the current frame's timestamp
   * so it knows how much to decode up to when it backtracks and decodes the next samples.
   */
  int64_t reverse_target_;

  /**
   * @brief Internal frame sample index variable
   *
   * Used by CacheAudioWorker() to mark which part of the audio frame to read from
   */
  int frame_sample_index_;

  /**
   * @brief Internal audio buffer write variable
   *
   * Used by CacheAudioWorker() to mark which part of the audio buffer to write to
   */
  qint64 audio_buffer_write;

  /**
   * @brief Internal variable that holds the playhead the last time the audio state was reset
   */
  long audio_target_frame;

  /**
   * @brief Main while loop condition to determine whether thread should continue looping
   *
   * Open() sets this to **TRUE**, Close() sets this to **FALSE**. If it's false, the main loop in run() will exit and
   * the thread will exit cleanly. It's not recommended to set this variable directly, use Open() and Close() instead.
   */
  std::atomic<bool> caching_;

  /**
   * @brief Internal variable for whether the current Cacher state is valid or not
   *
   * If there was an error opening the Cacher for any reason, this will be false.
   */
  std::atomic<bool> is_valid_state_;

  /**
   * @brief Internal function for opening the file handles and decoder
   *
   * After the thread has started, it'll call this function to start all resources necessary for caching. Any
   * FFmpeg decoding variables and filters are set up here.
   *
   * This is
   * fundamentally different from Open(), this is only meant to be called within the cacher thread and never from
   * outside and doesn't start the thread like Open() does.
   */
  void OpenWorker();

  /**
   * @brief Initialize a tone-generator clip (no media, audio track only)
   *
   * Allocates an audio frame with the correct format/layout/sample rate for synthetic tone generation.
   */
  void openWorkerToneClip();

  /**
   * @brief Open the media file and initialize the codec for decoding
   *
   * Handles format open, stream selection, codec allocation, hardware acceleration setup,
   * and codec open. Used by both video and audio footage paths.
   *
   * @param m       Footage metadata
   * @param ms      Media stream info for the clip's selected stream
   * @return true on success, false on error (caller should return early)
   */
  bool openWorkerOpenCodec(Footage* m, const FootageStream* ms);

  /**
   * @brief Set up the video AVFilter graph (buffersrc -> [yadif] -> format -> buffersink)
   *
   * Handles deinterlacing filter insertion and pixel format conversion. On failure,
   * frees the filter graph and nulls buffersrc_ctx/buffersink_ctx.
   *
   * @param ms  Media stream info (for interlacing detection)
   */
  void openWorkerVideoFilter(const FootageStream* ms);

  /**
   * @brief Set up the audio AVFilter graph (abuffer -> [atempo chain] -> abuffersink)
   *
   * Handles sample format/rate conversion, channel layout, and playback speed pitch correction.
   * On failure, frees the filter graph and nulls buffersrc_ctx/buffersink_ctx.
   *
   * @param m  Footage metadata (for speed multiplier)
   */
  void openWorkerAudioFilter(Footage* m);

  /**
   * @brief Internal function for starting a cache cycle
   *
   * This used to have more function, but now just differentiates between CacheVideoWorker() for video clips and
   * CacheAudioWorker() for audio clips.
   */
  void CacheWorker();

  /**
   * @brief Internal function for closing cacher
   *
   * Called if the main thread loop in run() exits by setting caching_ to **FALSE**. Free's up handles and memory
   * allocated by OpenWorker().
   */
  void CloseWorker();

  /**
   * @brief Internal function for resetting audio state
   *
   * This used to be a common function, but is now simply a legacy function for CacheAudioWorker(). Resets and
   * flushes decoders and seeks to the correct timestamp.
   */
  void Reset();

  /**
   * @brief Internal function for setting retrieved_frame and waking up any threads waiting for it
   *
   * @param f
   *
   * The frame to set as the retrieved frame.
   */
  void SetRetrievedFrame(AVFrame* f);

  /**
   * @brief Internal function to wake an external calling thread
   *
   * In some situations, Cache() may wait for the cacher to respond before returning. This is to assist in thread
   * synchronization, making sure the cacher has started working and has locked any resources it needs before any
   * other threads can access them (e.g. with a function like Retrieve() ). This must be called at the start of
   * any CacheVideoWorker() or CacheAudioWorker() control paths to ensure the render thread doesn't get stuck.
   */
  void WakeMainThread();

  /**
   * @brief Retrieve frame from decoder
   *
   * Retrieves the next decoded frame from the decoder. Depending on the source media, this frame may or may not be
   * suitable for usage later in the pipeline as it may or may not be the correct pixel/sample format. For a suitable
   * frame for the pipeline, use RetrieveFrameAndProcess() instead (which in turn uses this function anyway).
   *
   * @param f
   *
   * Frame buffer to decode frame into
   *
   * @return
   *
   * FFmpeg error code (>= 0 on success, a negative error code on failure)
   */
  int RetrieveFrameFromDecoder(AVFrame* f);

  /**
   * @brief Retrieve frame from decoder and run it through filter stack
   *
   * Retrieves the next decoded frame and runs it through the AVFilter stack to create an RGBA frame compatible with
   * the rest of the pipeline and OpenGL. Use this function if you need a ready-made frame.
   *
   * @param f
   *
   * A pointer to an AVFrame object. It does not need to be allocated, as this function allocates an AVFrame itself.
   * You'll also need to free it later with av_frame_free() (though ClipQueue will do this automatically if the frame is
   * added to it).
   *
   * @return
   *
   * FFmpeg error code (>= 0 on success, a negative error code on failure)
   */
  int RetrieveFrameAndProcess(AVFrame** f);

  /**
   * @brief Internal video caching function
   *
   * Performs one video cache cycle. Seeks the media and cleans old frames from the queue if necessary. Decodes frames
   * and adds them to the queue (after calculating whether they're necessary).
   */
  void CacheVideoWorker();

  /**
   * @brief Internal audio caching function
   *
   * Perform one audio cache cycle. Retrieves audio from decoder, reverses and changes speed if necessary, and sends
   * audio to the audio buffer which will later be sent to the audio output device.
   */
  void CacheAudioWorker();

  /**
   * @brief Fetch the next audio frame from the decoder/filter chain for footage clips
   *
   * Handles the inner decode loop including reverse audio seek-back, filter graph pull,
   * post-decode sample index adjustments, and audio effects application.
   *
   * @return true if a frame is ready for mixing, false if the outer loop should break
   */
  bool cacheAudioFetchFrame(AVFrame*& frame, int& nb_bytes, bool reverse_audio, bool& audio_just_reset, double last_fr,
                            long timeline_in, long target_frame, long frame_skip);

  /**
   * @brief Decode one audio frame from the filter graph (handles reverse/forward logic).
   *
   * @param audio_just_reset  True if this is the first frame after a seek reset
   * @return true if a frame was decoded and ready; false if the outer loop should break
   */
  bool cacheAudioDecodeOneFrame(AVFrame*& frame, bool reverse_audio, double timebase, bool audio_just_reset);

  /**
   * @brief Result codes for cacheAudioMixToBuffer
   */
  enum AudioMixResult { AudioMixContinue, AudioMixBreak, AudioMixReturn };

  /**
   * @brief Mix decoded audio samples into the internal ring buffer
   *
   * Locks audio_write_lock, mixes samples with existing buffer contents, handles
   * scrub notification and frame_sample_index_ cycling.
   *
   * @return AudioMixContinue to continue the outer loop, AudioMixBreak to break, AudioMixReturn to return immediately
   */
  AudioMixResult cacheAudioMixToBuffer(AVFrame* frame, int& nb_bytes, long timeline_out);

  /**
   * @brief Reverse the samples in an audio frame in-place
   *
   * Swaps samples from front to back so the frame plays in reverse.
   */
  static void reverseAudioSamples(AVFrame* frame);

  /**
   * @brief Adjust sample indices and buffer write position after decoding a new audio frame
   *
   * Updates frame_sample_index_ and audio_buffer_write based on the newly decoded frame,
   * handles seek-reset sample alignment, frame skip offsets, and negative index correction.
   *
   * @return true on success, false if audio_buffer_write could not be initialized (caller should abort)
   */
  bool cacheAudioPostDecode(AVFrame* frame, int& nb_bytes, bool reverse_audio, bool& audio_just_reset, double timebase,
                            double last_fr, long timeline_in, long target_frame, long frame_skip);

  /**
   * @brief Pull one filtered frame from the AVFilter graph, feeding the decoder as needed
   *
   * Handles the buffersink pull loop with decoder feeding and EOF detection.
   *
   * @param frame      Output frame from the filter graph
   * @param reverse_audio  Whether audio is playing in reverse
   * @return FFmpeg return code (>= 0 on success, negative on error/EOF)
   */
  int cacheAudioPullFiltered(AVFrame* frame, bool reverse_audio);

  /**
   * @brief Accumulate and finalize a reversed audio segment
   *
   * During reverse playback, decoded frames are accumulated into a reverse buffer.
   * When the reverse target is reached (or EOF), the accumulated samples are reversed
   * in-place and the output frame is set.
   *
   * @param frame        Current decoded frame (source samples)
   * @param out_frame    Set to the reversed frame when complete
   * @param loop         Current iteration count in the decode loop
   * @param ret          FFmpeg return code from the last filter pull
   * @param timebase     Stream time base as a double
   * @return true if a complete reversed frame is ready (caller should break), false to continue
   */
  bool cacheAudioAccumulateReverse(AVFrame* frame, AVFrame*& out_frame, int loop, int ret, double timebase);

  /**
   * @brief Internal function using the Cacher's known information to determine whether this media is playing in reverse
   */
  bool IsReversed();

  // ---------------------------------------------------------------------------
  // Private helpers — video caching
  // ---------------------------------------------------------------------------

  /**
   * @brief Seek the decoder to a position before target_pts and return the first decoded frame.
   *
   * Loops (up to ts=0) until a frame before target_pts is obtained. Clears the frame queue on entry.
   * On return, decoded_frame holds an allocated AVFrame (caller is responsible for it).
   * seeked_to_zero is set to true if the loop bottomed out at timestamp 0.
   */
  int cacheVideoSeekToTarget(int64_t target_pts, int64_t second_pts, AVFrame*& decoded_frame, bool& seeked_to_zero);

  /**
   * @brief Rebuild a video filter graph that deinterlaces (yadif), dropping the frames it holds from before a seek.
   *
   * No-op on a graph without yadif. On failure the graph is gone and RetrieveFrameAndProcess() returns an error.
   */
  void cacheVideoResetDeinterlacer();

  /**
   * @brief Update retrieved_frame from a newly decoded frame if not already set.
   *
   * Checks exact-match, ahead-of-target-with-queue, and seeked-to-zero fallback cases.
   * seeked_to_zero may be cleared if the seeked-to-zero fallback is used.
   */
  void cacheVideoMaybeSetRetrieved(AVFrame* decoded_frame, int64_t target_pts, bool& seeked_to_zero);

  /**
   * @brief Whether the running pass may serve the request waiting now (see cacher_video.cpp)
   */
  bool passServesRequest() const;

  /**
   * @brief Trim the front of the queue when FRAME_QUEUE_TYPE_FRAMES previous limit is exceeded.
   */
  void cacheVideoTrimPreviousFrames(int64_t target_pts, int64_t minimum_ts);

  /**
   * @brief Evict queued frames older than minimum_ts (FRAME_QUEUE_TYPE_SECONDS previous limit).
   *
   * Keeps at least one frame and never evicts retrieved_frame.
   */
  void cacheVideoEvictBeforeTimestamp(int64_t minimum_ts);

  /**
   * @brief Cache a single still-image frame (infinite_length clips).
   */
  void cacheVideoStillImage();

  /**
   * @brief Cache frames for a dynamic (non-still-image) clip.
   */
  void cacheVideoDynamicClip();

  /**
   * @brief Process one decoded frame inside the decode loop.
   *
   * Returns true if the caller should break out of the decode loop.
   *
   * @param previous_queue_type   FRAME_QUEUE_TYPE_FRAMES or FRAME_QUEUE_TYPE_SECONDS (for previous/behind frames)
   * @param upcoming_queue_type   FRAME_QUEUE_TYPE_FRAMES or FRAME_QUEUE_TYPE_SECONDS (for upcoming frames)
   */
  bool cacheVideoProcessDecodedFrame(AVFrame* decoded_frame, int retrieve_code, int64_t target_pts,
                                     bool& seeked_to_zero, int previous_queue_type, int upcoming_queue_type,
                                     int64_t minimum_ts, int64_t maximum_ts, int& frames_greater_than_target);

  // ---------------------------------------------------------------------------
  // Private helpers — codec open / filter setup
  // ---------------------------------------------------------------------------

  /**
   * @brief Attempt to initialise hardware-accelerated decoding on codecCtx.
   *
   * Tries the platform-specific HW device type(s) in order and sets hw_device_ctx on success.
   * Falls back silently to software if none are available.
   */
  void openWorkerTryHwAccel();

  /**
   * @brief Reopen the decoder in software and hand it the packet in pkt, after the hardware decoder refused it.
   *
   * Only before the clip's first frame; false when there is nothing to fall back from or to retry.
   */
  bool retryPacketInSoftware();

  /**
   * @brief Build the atempo filter chain for pitch-preserving speed adjustment.
   *
   * Creates one or more atempo filter nodes between last_filter and the next stage.
   * Returns false and sets ok=false on any filter creation failure.
   */
  bool openWorkerBuildAtempoChain(double playback_speed, AVFilterContext*& last_filter, bool& ok);
  bool openWorkerCreateAudioFilters(int target_sample_rate, AVFilterContext*& aformat_ctx);

  // ---------------------------------------------------------------------------
  // Private helpers — CacheAudioWorker
  // ---------------------------------------------------------------------------

  /**
   * @brief Fetch the next audio frame dispatch: null-media, footage, or unknown.
   *
   * Handles the if/else if/else media-type dispatch inside CacheAudioWorker's loop.
   * Sets frame and nb_bytes on success.
   *
   * @return true if a frame was fetched and mixing should continue, false if the loop should break.
   */
  bool cacheAudioWorkerFetchFrame(AVFrame*& frame, int& nb_bytes, bool reverse_audio, bool& audio_just_reset,
                                  double last_fr, long timeline_in, long timeline_out, long target_frame,
                                  long frame_skip);

  /**
   * @brief Finalize a CacheAudioWorker cycle: record scrub contribution and wake audio consumer.
   */
  void cacheAudioWorkerFinalize(qint64 scrub_bytes_mixed);

  // ---------------------------------------------------------------------------
  // Private helpers — Cache() queue search
  // ---------------------------------------------------------------------------

  /**
   * @brief Search the frame queue for a frame matching target_pts.
   *
   * Sets retrieved_frame and returns true if an exact or close match is found.
   * Must be called with retrieve_lock_ and queue_ both locked.
   */
  bool cacheFindFrameInQueue(int64_t target_pts);
  bool cacheServeStillImage();
  bool cacheTryQueueHit();
  void cacheWaitForResponse();
};

// Seconds of interleaved S16 audio in `nb_bytes` (defined in cacher_audio.cpp).
double bytes_to_seconds(qint64 nb_bytes, int nb_channels, int sample_rate);

#endif  // CACHER_H
