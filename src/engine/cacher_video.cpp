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

#include "cacher.h"

#include <QtMath>

#include "project/projectelements.h"
#include "rendering/renderfunctions.h"
#include "global/config.h"
#include "global/debug.h"

// Returns the timestamp of the keyframe a BACKWARD seek to target_pts would land on,
// or AV_NOPTS_VALUE if the container index can't tell.
static int64_t seek_landing_timestamp(AVFormatContext* formatCtx, int stream_index, int64_t target_pts) {
  AVStream* st = formatCtx->streams[stream_index];
  int entry = av_index_search_timestamp(st, target_pts, AVSEEK_FLAG_BACKWARD);
  if (entry < 0) return AV_NOPTS_VALUE;
#if LIBAVFORMAT_VERSION_INT >= AV_VERSION_INT(58, 78, 100)
  const AVIndexEntry* e = avformat_index_get_entry(st, entry);
  return (e != nullptr) ? e->timestamp : AV_NOPTS_VALUE;
#else
  return st->index_entries[entry].timestamp;
#endif
}

// Where a seek that hit EOF goes next: just before the keyframe it landed on (container index), else the furthest frame
// decoded since the clip opened, else the stream's declared last frame. AV_NOPTS_VALUE when none is known.
int64_t Cacher::cacheVideoLastDecodable(int64_t seek_ts) {
  const int64_t landing = seek_landing_timestamp(formatCtx, clip->media_stream_index(), seek_ts);
  if (landing != AV_NOPTS_VALUE && landing > 0) return landing - 1;
  if (latest_decoded_pts_ != AV_NOPTS_VALUE) return latest_decoded_pts_;
  // The probe's rate (av_guess_frame_rate()): avg_frame_rate can be the time base, not a frame rate (raw DV: 60000/1)
  const AVRational rate = av_guess_frame_rate(formatCtx, stream, nullptr);
  if (stream->duration != AV_NOPTS_VALUE && rate.num > 0 && rate.den > 0) {
    const int64_t start = (stream->start_time != AV_NOPTS_VALUE) ? stream->start_time : 0;
    return start + stream->duration - av_rescale_q(1, av_inv_q(rate), stream->time_base);
  }
  return AV_NOPTS_VALUE;
}

// The playhead's pts in the video stream, clamped to the media's real end. Clip time 0 is the stream's first frame:
// a stream starting after 0 (MPEG-TS, an MP4 muxed audio first) is offset by its start_time, as the audio path does.
// A negative or unknown start_time counts from 0.
int64_t Cacher::videoTargetPts(long playhead) const {
  const int64_t start = (stream != nullptr) ? qMax(int64_t(0), stream->start_time) : 0;
  return clampToVideoEnd(seconds_to_timestamp(clip, playhead_to_clip_seconds(clip, playhead)) + start);
}

// Whether this pass may serve the request waiting now. One that came in while it ran (playhead_ moved on) waits for the
// next pass (CacheVideoWorker() runs again) when it needs that exact frame: an export, a paused viewer. The pass used
// to hand it its own queue's last frame, a frame or more early. Playback and scrubbing keep taking it: the nearest
// frame decoded so far beats waiting while the decode is behind (the next pass may seek and re-decode a GOP).
bool Cacher::passServesRequest() const {
  if (pass_playhead_ == playhead_) return true;
  return !clip->OpenedForExport() && (playback_speed_ != 0 || scrubbing_);
}

// yadif outputs a frame once it holds the next one and keeps the one before: after a seek it would hand out fields from
// before it, with their old timestamps, ahead of the new position's. A fresh graph forgets them. Progressive graphs
// hold no frame and are kept.
void Cacher::cacheVideoResetDeinterlacer() {
  if (filter_graph == nullptr || avfilter_graph_get_filter(filter_graph, "yadif") == nullptr) return;
  avfilter_graph_free(&filter_graph);
  buffersrc_ctx = nullptr;
  buffersink_ctx = nullptr;
  filter_graph = avfilter_graph_alloc();
  if (filter_graph != nullptr) openWorkerVideoFilter(clip->media_stream());
}

void Cacher::CacheVideoWorker() {
  // Skip video caching if filter graph failed to initialize
  if (filter_graph == nullptr) {
    WakeMainThread();
    return;
  }

  pass_playhead_ = playhead_;

  // is this media a still image?
  if (clip->media_stream() != nullptr && clip->media_stream()->infinite_length) {

    // for efficiency, we do slightly different things for a still image

    // if we already queued a frame, we don't actually need to cache anything, so we only retrieve a frame if not
    if (queue_.size() == 0) {

      // retrieve a single frame

      // main thread waits until cacher starts fully, wake it up here
      WakeMainThread();

      AVFrame* still_image_frame;

      if (RetrieveFrameAndProcess(&still_image_frame) >= 0) {

        queue_.lock();
        queue_.append(still_image_frame);
        queue_.unlock();

        SetRetrievedFrame(still_image_frame);
      } else {
        av_frame_free(&still_image_frame);
      }

    }

  } else {
    // this media is not a still image and will require more complex caching

    // main thread waits until cacher starts fully, wake it up here
    WakeMainThread();

    // determine if this media is reversed, which will affect how the queue is constructed
    bool reversed = IsReversed();

    // get the timestamp we want in terms of the media's timebase (a target past the media's real end is its last frame)
    int64_t target_pts = videoTargetPts(pass_playhead_);

    // get the value of one second in terms of the media's timebase
    int64_t second_pts = seconds_to_timestamp(clip, 1); // FIXME: possibly magic number?

    // check which range of frames we have in the queue
    int64_t earliest_pts = INT64_MAX;
    int64_t latest_pts = INT64_MIN;
    int frames_greater_than_target = 0;

    queue_.lock();
    for (int i=0;i<queue_.size();i++) {
      // cache earliest and latest timestamps in the queue
      earliest_pts = qMin(earliest_pts, queue_.at(i)->pts);
      latest_pts = qMax(latest_pts, queue_.at(i)->pts);

      // count upcoming frames
      if (queue_.at(i)->pts > target_pts) {
        frames_greater_than_target++;
      }
    }
    queue_.unlock();

    // If we have to seek ahead, we may want to re-use the frame we retrieved later in the pipeline.
    AVFrame* decoded_frame;
    bool have_existing_frame_to_use = false;
    bool seeked_to_zero = false;

    // check if the frame is within this queue or if we'll have to seek elsewhere to get it
    // (we check for one second of time after latest_pts, because if it's within that range it'll likely be faster to
    // play up to that frame than seek to it)
    bool need_seek = (target_pts < earliest_pts || target_pts > latest_pts + second_pts || queue_.size() == 0);

    // Seek-storm guard (#57): when decode falls behind during forward playback, a BACKWARD
    // seek lands on the keyframe preceding the target. On long-GOP media that keyframe is
    // often one we already decoded past — the seek would throw the queue away and re-decode
    // the same GOP, repeatedly, without ever catching up. If the container index tells us
    // the landing keyframe is at or before our latest decoded frame, decoding forward is
    // strictly cheaper: keep going instead.
    if (need_seek && queue_.size() > 0 && target_pts > latest_pts) {
      int64_t landing = seek_landing_timestamp(formatCtx, clip->media_stream_index(), target_pts);
      if (landing != AV_NOPTS_VALUE && landing <= latest_pts) {
        need_seek = false;
      }
    }

    // Carries the seek's own retrieve status (EOF/error) into the first pass of the decode
    // loop below, instead of that pass assuming a blanket success for the reused frame.
    int seek_retrieve_code = 0;

    if (need_seek) {
      // we need to seek to retrieve this frame

      int64_t zero = 0;

      // A seek landing past its target pays another, a second earlier. MPEG-PS/TS (no keyframe index; PS indexes
      // every packet as one) always land past it, on the keyframe after the packet the seek finds, DV a frame past.
      // Start each seek as far before the target as this clip's seeks have overshot so far: after its first, they land
      // at or before.
      // CBA: an overshoot counts for at most a second, so one wild landing can't make every later seek decode far
      // back; a format overshooting more keeps paying the step back.
      int64_t seek_ts = qMax(zero, target_pts - seek_overshoot_);

      // Some formats don't seek reliably to the last keyframe, as a result we need to seek in a loop to ensure we
      // get a frame prior to the timestamp: a second further back while the landing frame is past the target. EOF
      // instead means nothing is decodable from the landing point to the end: the target is past the media's real end
      // (a proxy a frame short of its original, a container that overstates its length). Jump once to where the media
      // is known to decode, then step back doubling the step: a few passes however far past the end, not one per
      // second.
      int64_t eof_step = second_pts;
      bool jumped = false;
      do {

        // if we already allocated a frame here, we'd better free it
        if (have_existing_frame_to_use) {
          av_frame_free(&decoded_frame);
        }

        // If we already seeked to a timestamp of zero, there's no further we can go, so we have to exit the loop if so
        seeked_to_zero = (seek_ts == 0);

        avcodec_flush_buffers(codecCtx);
        last_raw_video_pts_ = AV_NOPTS_VALUE;
        skip_to_keyframe_ = kSeekSkipFrames;
        cacheVideoResetDeinterlacer();
        av_seek_frame(formatCtx, clip->media_stream_index(), seek_ts, AVSEEK_FLAG_BACKWARD);

        seek_retrieve_code = RetrieveFrameAndProcess(&decoded_frame);
        if (seek_retrieve_code >= 0 && decoded_frame->pts != AV_NOPTS_VALUE && decoded_frame->pts > target_pts
            && !seeked_to_zero) {
          seek_overshoot_ = qMax(seek_overshoot_, qMin(second_pts, decoded_frame->pts - seek_ts));
        }

        //qDebug() << "Target:" << target_pts << "Seek:" << seek_ts << "Frame:" << decoded_frame->pts;

        if (seek_retrieve_code == AVERROR_EOF) {
          const int64_t known = jumped ? AV_NOPTS_VALUE : cacheVideoLastDecodable(seek_ts);
          jumped = true;
          if (known != AV_NOPTS_VALUE && known < seek_ts) {
            seek_ts = qMax(zero, known);
          } else {
            seek_ts = qMax(zero, seek_ts - eof_step);
            eof_step *= 2;
          }
        } else {
          seek_ts = qMax(zero, seek_ts - second_pts);
        }

        have_existing_frame_to_use = true;
      } while (
          (seek_retrieve_code == AVERROR_EOF ||
           (seek_retrieve_code >= 0 && (decoded_frame->pts == AV_NOPTS_VALUE || decoded_frame->pts > target_pts))) &&
          !seeked_to_zero);

      // also we assume none of the frames in the queue are usable
      queue_.lock();
      queue_.clear();
      queue_.unlock();

      // reset upcoming frame count and latest pts for later calculations
      frames_greater_than_target = 0;
      latest_pts = INT64_MIN;
    }

    // get values on old frames to remove from the queue

    // for FRAME_QUEUE_TYPE_SECONDS, this is used to store the maximum timestamp
    // for FRAME_QUEUE_TYPE_FRAMES, this is used to store the maximum number of frames that can be added
    int64_t minimum_ts;

    // check if we can add more frames to this queue or not

    // for FRAME_QUEUE_TYPE_SECONDS, this is used to store the maximum timestamp
    // for FRAME_QUEUE_TYPE_FRAMES, this is used to store the maximum number of frames that can be added
    int64_t maximum_ts;

    // Get queue configuration
    int previous_queue_type, upcoming_queue_type;
    double previous_queue_size, upcoming_queue_size;

    // For reversed playback, we flip the queue stats as "upcoming" frames are going to be played before the "previous"
    // frames now
    if (reversed) {
      previous_queue_type = amber::CurrentConfig.upcoming_queue_type;
      previous_queue_size = amber::CurrentConfig.upcoming_queue_size;
      upcoming_queue_type = amber::CurrentConfig.previous_queue_type;
      upcoming_queue_size = amber::CurrentConfig.previous_queue_size;
    } else {
      previous_queue_type = amber::CurrentConfig.previous_queue_type;
      previous_queue_size = amber::CurrentConfig.previous_queue_size;
      upcoming_queue_type = amber::CurrentConfig.upcoming_queue_type;
      upcoming_queue_size = amber::CurrentConfig.upcoming_queue_size;
    }

    // Determine "previous" queue statistics
    if (previous_queue_type == amber::FRAME_QUEUE_TYPE_FRAMES) {
      // get the maximum number of previous frames that can be in the queue
      minimum_ts = qCeil(previous_queue_size);
    } else {
      // get the minimum frame timestamp that can be added to the queue
      // (qRound64: stream timestamps overflow qRound's int return past 2^31,
      // ~6.6 hours into a file with a 90kHz timebase)
      minimum_ts = qRound64(target_pts - second_pts * previous_queue_size);
    }

    // Determine "upcoming" queue statistics
    if (upcoming_queue_type == amber::FRAME_QUEUE_TYPE_FRAMES) {
      maximum_ts = qCeil(upcoming_queue_size);
    } else {
      // get the maximum frame timestamp that can be added to the queue
      maximum_ts = qRound64(target_pts + second_pts * upcoming_queue_size);
    }

    // if we already have the maximum number of upcoming frames, don't bother running the retrieving any frames at all
    bool start_loop = true;
    if ((upcoming_queue_type == amber::FRAME_QUEUE_TYPE_FRAMES && frames_greater_than_target >= maximum_ts)
        || (upcoming_queue_type == amber::FRAME_QUEUE_TYPE_SECONDS && latest_pts > maximum_ts)) {
      start_loop = false;
    }

    // Free the seeked frame if we won't enter the decode loop
    if (have_existing_frame_to_use && !start_loop) {
      av_frame_free(&decoded_frame);
      have_existing_frame_to_use = false;
    }

    if (start_loop) {

      interrupt_ = false;
      do {

        // retrieve raw RGBA frame from decoder + filter stack
        int retrieve_code = 0;

        // if we retrieved a perfectly good frame earlier by checking the seek, use that here
        if (!have_existing_frame_to_use) {
          retrieve_code = RetrieveFrameAndProcess(&decoded_frame);
        } else {
          // The seek already decoded this frame: carry its status too (EOF / error), not a blanket success
          retrieve_code = seek_retrieve_code;
          have_existing_frame_to_use = false;
        }

        if (retrieve_code < 0 && retrieve_code != AVERROR_EOF) {

          // for some reason we were unable to retrieve a frame, likely a decoder error so we report it
          // again, an EOF isn't an "error" but will how we add frames (see below)

          qCritical() << "Failed to retrieve frame from buffersink." << retrieve_code;
          av_frame_free(&decoded_frame);
          break;

        } else if (retrieve_code == AVERROR_EOF) {

          // EOF hands back the frame RetrieveFrameAndProcess() allocated, which nothing filled: never queue or retrieve
          // it. A target past the media's last frame then gets the last decoded one, the closest-frame fallback below.
          av_frame_free(&decoded_frame);
          // The media's real end, when frames were decoded since the last seek: later targets past it are served that
          // frame without seeking again (Cache(), clampToVideoEnd() above)
          queue_.lock();
          if (!queue_.isEmpty()) video_end_pts_ = latest_decoded_pts_;
          queue_.unlock();
          break;

        } else if (decoded_frame->pts != AV_NOPTS_VALUE) {

          if (latest_decoded_pts_ == AV_NOPTS_VALUE || decoded_frame->pts > latest_decoded_pts_) {
            latest_decoded_pts_ = decoded_frame->pts;
          }

          // check if this frame exceeds the minimum timestamp
          if (previous_queue_type == amber::FRAME_QUEUE_TYPE_SECONDS
              && decoded_frame->pts < minimum_ts) {

            // if so, we don't need it
            av_frame_free(&decoded_frame);

          } else {

            if (retrieved_frame == nullptr && passServesRequest()) {
              if (decoded_frame->pts == target_pts) {

                // We retrieved the exact frame we're looking for

                SetRetrievedFrame(decoded_frame);

              } else if (decoded_frame->pts > target_pts) {

                if (queue_.size() > 0) {

                  SetRetrievedFrame(queue_.last());

                } else if (seeked_to_zero) {

                  // If this flag is set but we still got a frame after the target timestamp, it means this was somehow
                  // the earliest frame we could get
                  SetRetrievedFrame(decoded_frame);
                  seeked_to_zero = false;

                }

              }
            }

            // add the frame to the queue
            queue_.lock();
            queue_.append(decoded_frame);
            queue_.unlock();

            // check the amount of previous frames in the queue by using the current queue size for if we need to
            // remove any old entries (assumes the queue is chronological)
            if (previous_queue_type == amber::FRAME_QUEUE_TYPE_FRAMES) {

              int previous_frame_count = 0;

              queue_.lock();
              if (decoded_frame->pts < target_pts) {
                // if this frame is before the target frame, make sure we don't add too many of them
                previous_frame_count = queue_.size();
              } else {
                // if this frame is after the target frame, clean up any previous frames before it
                // TODO is there a faster way to do this?

                for (int i=0;i<queue_.size();i++) {
                  if (queue_.at(i)->pts > target_pts) {
                    break;
                  } else {
                    previous_frame_count++;
                  }
                }

              }

              // remove frames while the amount of previous frames exceeds the maximum
              while (previous_frame_count > minimum_ts) {
                queue_.removeFirst();
                previous_frame_count--;
              }
              queue_.unlock();

            } else {

              // FRAME_QUEUE_TYPE_SECONDS: frames older than the window were only discarded
              // on arrival (above), never evicted once queued — during continuous playback
              // the queue grew unbounded. Evict them here, keeping at least one frame and
              // never the retrieved frame.
              queue_.lock();
              while (queue_.size() > 1 && queue_.first()->pts < minimum_ts && queue_.first() != retrieved_frame) {
                queue_.removeFirst();
              }
              queue_.unlock();

            }

            // check if the queue is full according to amber::CurrentConfig
            if (upcoming_queue_type == amber::FRAME_QUEUE_TYPE_FRAMES) {

              // if this frame is later than the target, it's an "upcoming" frame
              if (decoded_frame->pts > target_pts) {

                // we started a count of upcoming frames above, we can continue it here
                frames_greater_than_target++;

                // compare upcoming frame count with maximum upcoming frames (maximum_ts)
                if (frames_greater_than_target >= maximum_ts) {
                  break;
                }
              }

            } else if (decoded_frame->pts > maximum_ts) { // for `upcoming_queue_type == amber::FRAME_QUEUE_TYPE_SECONDS`
              break;
            }

          }



        } else {

          // No timestamp to place it in the queue: free it, the decode loop allocates a fresh frame on the next pass
          av_frame_free(&decoded_frame);

        }
      } while (!interrupt_);

    }

  }

  // If we couldn't find the exact target frame, fall back to the closest available frame
  if (retrieved_frame == nullptr && passServesRequest()) {
    if (!queue_.isEmpty()) {
      qDebug() << "Exact frame not found, using closest available frame from queue";
      SetRetrievedFrame(queue_.last());
    } else {
      qCritical() << "Couldn't retrieve an appropriate frame. This is an error and may mean this media is corrupt.";
      SetRetrievedFrame(nullptr);
    }
  }
}

// A driver can open a stream and then refuse to decode it (radeonsi: MJPEG 4:4:4, "Unsupported sampling factor"), which
// left the clip black. Only before the first frame: the filter graph locks its input to the first frame's layout (NV12
// from the transfer) and would misread software frames, buffersrc never renegotiates.
bool Cacher::retryPacketInSoftware() {
  // av_read_frame leaves pkt blank on a read error: then it isn't the decoder's fault and there is nothing to retry
  if (hw_device_ctx == nullptr || buffersrc_params_set_ || pkt == nullptr || pkt->size <= 0) return false;

  AVCodecContext* sw_ctx = avcodec_alloc_context3(codec);
  if (sw_ctx == nullptr) return false;
  avcodec_parameters_to_context(sw_ctx, stream->codecpar);
  AVDictionary* sw_opts = nullptr;
  av_dict_set(&sw_opts, "threads", "auto", 0);
  const int open_ret = avcodec_open2(sw_ctx, codec, &sw_opts);
  av_dict_free(&sw_opts);
  if (open_ret < 0) {
    avcodec_free_context(&sw_ctx);
    return false;
  }

  qWarning() << "Hardware decoder refused" << clip->name() << "- falling back to software decoding";
  avcodec_free_context(&codecCtx);
  codecCtx = sw_ctx;
  av_buffer_unref(&hw_device_ctx);
  // CBA: retries only the last packet; a hardware decoder that fails after taking several (frame threads) loses the
  // earlier ones, which for a first frame is at worst a few grey frames until the next keyframe
  return avcodec_send_packet(codecCtx, pkt) >= 0;
}

int Cacher::RetrieveFrameFromDecoder(AVFrame* f) {
  if (!f) {
    qWarning() << "Cacher::RetrieveFrameFromDecoder: frame is null";
    return -1;
  }
  int result = 0;
  int receive_ret;

  // A packet the decoder refuses as invalid is skipped for the next one: after a seek into MPEG-PS the first MP2 packet
  // starts mid-frame, and giving up there left the clip silent from the seek on.
  // CBA: at most kMaxInvalidPackets in a row, then the error goes up as before (a stream that never decodes).
  constexpr int kMaxInvalidPackets = 64;
  int invalid_packets = 0;

  // do we need to retrieve a new packet for a new frame?
  av_frame_unref(f);
  while ((receive_ret = avcodec_receive_frame(codecCtx, f)) == AVERROR(EAGAIN)) {
    int read_ret = 0;
    do {
      if (pkt->buf != nullptr) {
        av_packet_unref(pkt);
      }
      read_ret = av_read_frame(formatCtx, pkt);
    } while (read_ret >= 0 && pkt->stream_index != clip->media_stream_index());

    if (read_ret >= 0) {
      int send_ret = avcodec_send_packet(codecCtx, pkt);
      if (send_ret == AVERROR_INVALIDDATA && invalid_packets++ < kMaxInvalidPackets) continue;
      if (send_ret < 0) {
        qCritical() << "Failed to send packet to decoder." << send_ret;
        if (!retryPacketInSoftware()) return send_ret;
      }
    } else {
      if (read_ret == AVERROR_EOF) {
        int send_ret = avcodec_send_packet(codecCtx, nullptr);
        if (send_ret < 0) {
          qCritical() << "Failed to send packet to decoder." << send_ret;
          return send_ret;
        }
      } else {
        qCritical() << "Could not read frame." << read_ret;
        return read_ret; // skips trying to find a frame at all
      }
    }
  }
  // The packet that just failed is still in pkt. Recurses once at most: the retry drops the hardware decoder.
  if (receive_ret < 0 && receive_ret != AVERROR_EOF && retryPacketInSoftware()) {
    return RetrieveFrameFromDecoder(f);
  }
  if (receive_ret < 0) {
    if (receive_ret != AVERROR_EOF) qCritical() << "Failed to receive packet from decoder." << receive_ret;
    result = receive_ret;
  }

  // If the frame is in hardware format, transfer to software
  if (result >= 0 && hw_device_ctx != nullptr && f->format != AV_PIX_FMT_NONE) {
    const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(static_cast<AVPixelFormat>(f->format));
    if (desc != nullptr && (desc->flags & AV_PIX_FMT_FLAG_HWACCEL)) {
      AVFrame* sw_frame = av_frame_alloc();
      if (av_hwframe_transfer_data(sw_frame, f, 0) < 0) {
        qWarning() << "Failed to transfer hw frame to software";
        av_frame_free(&sw_frame);
        result = AVERROR(ENOTSUP);
      } else {
        av_frame_copy_props(sw_frame, f);
        av_frame_unref(f);
        av_frame_move_ref(f, sw_frame);
        av_frame_free(&sw_frame);
      }
    }
  }

  return result;
}

static bool frame_is_key(const AVFrame* f) {
#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(58, 29, 100)
  return (f->flags & AV_FRAME_FLAG_KEY) != 0;
#else
  return f->key_frame != 0;
#endif
}

int Cacher::RetrieveFrameAndProcess(AVFrame **f)
{
  if (!f) {
    qWarning() << "Cacher::RetrieveFrameAndProcess: output frame pointer is null";
    return -1;
  }
  // error codes from FFmpeg
  int retrieve_code, read_code = 0, send_code;

  // frame for FFmpeg to decode into
  *f = av_frame_alloc();
  // No graph: rebuilding it after a seek failed (cacheVideoResetDeinterlacer())
  if (buffersink_ctx == nullptr) return AVERROR(EINVAL);

  // loop to pull frames from the AVFilter stack
  while ((retrieve_code = av_buffersink_get_frame(buffersink_ctx, *f)) == AVERROR(EAGAIN)) {

    // retrieve frame from decoder
    read_code = RetrieveFrameFromDecoder(frame_);

    if (read_code >= 0) {

      // we retrieved a decoded video frame, which we will send to the AVFilter stack to convert to RGBA (with other
      // adjustments if necessary)

      // After a seek, MPEG-4 Part 2 (in MPEG-PS/TS, which seek between keyframes) hands out the frames before the
      // next keyframe decoded from the missing reference: grey. MPEG-2, H.264 and HEVC decoders hold those back.
      // CBA: at most kSeekSkipFrames, then frames go through as before: a stream without keyframes (intra refresh)
      // still decodes, a GOP longer than that shows its first frames grey. Raise it if such GOPs turn up.
      if (skip_to_keyframe_ > 0) {
        if (!frame_is_key(frame_)) {
          skip_to_keyframe_--;
          av_frame_unref(frame_);
          continue;
        }
        skip_to_keyframe_ = 0;
      }

      // A frame whose packet had no pts of its own (MPEG-PS: one pts per packet, a packet can start several frames)
      // has only the decoder's guess, and the last one out of the decoder not even that: the frame before's plus a
      // frame. Without a timestamp the frame has no place in the queue and is dropped.
      if (frame_->pts == AV_NOPTS_VALUE) frame_->pts = frame_->best_effort_timestamp;
      if (frame_->pts == AV_NOPTS_VALUE && last_raw_video_pts_ != AV_NOPTS_VALUE) {
        const AVRational rate = av_guess_frame_rate(formatCtx, stream, nullptr);
        if (rate.num > 0 && rate.den > 0) {
          frame_->pts = last_raw_video_pts_ + av_rescale_q(1, av_inv_q(rate), stream->time_base);
        }
      }
      last_raw_video_pts_ = frame_->pts;

      // On the first successful decode after (re)opening the filter graph, lock the buffersrc
      // to the actual frame layout. For software decoding this matches what we seeded from
      // stream->codecpar in openWorkerVideoFilter(). For hardware decoding, the post-transfer
      // software format (NV12, P010, ...) differs from codecpar's hwaccel format, so without
      // this FFmpeg logs "Changing video frame properties on the fly is not supported" for
      // every single frame. hw_frames_ctx is left null because frames are already transferred
      // to system memory in RetrieveFrameFromDecoder before reaching this point.
      if (!buffersrc_params_set_ && buffersrc_ctx != nullptr) {
        AVBufferSrcParameters* bsp = av_buffersrc_parameters_alloc();
        if (bsp != nullptr) {
          bsp->format = frame_->format;
          bsp->width = frame_->width;
          bsp->height = frame_->height;
          bsp->sample_aspect_ratio = frame_->sample_aspect_ratio;
          bsp->time_base = stream->time_base;
          bsp->hw_frames_ctx = nullptr;
          int set_ret = av_buffersrc_parameters_set(buffersrc_ctx, bsp);
          av_free(bsp);
          if (set_ret < 0) {
            qWarning() << "Failed to set buffersrc parameters from first frame:" << set_ret;
          }
        }
        buffersrc_params_set_ = true;
      }

      if ((send_code = av_buffersrc_add_frame_flags(buffersrc_ctx, frame_, AV_BUFFERSRC_FLAG_KEEP_REF)) < 0) {
        qCritical() << "Failed to add frame to buffer source." << send_code;
        break;
      }

      // we don't need the original frame to we free it here
      av_frame_unref(frame_);

    } else {

      // AVERROR_EOF means we've reached the end of the file, not technically an error, but it's useful to know that
      // there are no more frames in this file
      if (read_code != AVERROR_EOF) {
        qCritical() << "Failed to read frame." << read_code;
      } else if (avfilter_graph_get_filter(filter_graph, "yadif") != nullptr) {
        // yadif lets a frame out once it holds the next one: the last frame waits for the end of the stream. That
        // closes the graph, which the next seek rebuilds (cacheVideoResetDeinterlacer()).
        av_buffersrc_add_frame_flags(buffersrc_ctx, nullptr, 0);
        retrieve_code = av_buffersink_get_frame(buffersink_ctx, *f);
        if (retrieve_code >= 0) read_code = 0;
      }
      break;
    }
  }

  if (read_code == AVERROR_EOF) {
    return AVERROR_EOF;
  }
  // yadif at field rate (mode=3) outputs in half the stream's time base, pts doubled: back to the stream's, which
  // every target, queue lookup and seek compares against. A no-op without yadif (same time base).
  if (retrieve_code >= 0 && (*f)->pts != AV_NOPTS_VALUE) {
    (*f)->pts = av_rescale_q((*f)->pts, av_buffersink_get_time_base(buffersink_ctx), stream->time_base);
  }
  return retrieve_code;
}
