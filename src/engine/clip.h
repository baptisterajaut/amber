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

#ifndef CLIP_H
#define CLIP_H

#include <rhi/qrhi.h>
#include <QMutex>
#include <QVector>
#include <QWaitCondition>
#include <atomic>
#include <memory>

#include "cacher.h"

#include "effects/effect.h"
#include "effects/transition.h"
#include "engine/undo/comboaction.h"
#include "project/footage.h"
#include "project/media.h"

#include "core/marker.h"

extern "C" {
#include <libavfilter/avfilter.h>
#include <libavformat/avformat.h>
}

enum ClipLoopMode { kLoopNone = 0, kLoopLoop = 1, kLoopClamp = 2 };

struct ClipSpeed {
  ClipSpeed();
  double value{1.0};
  bool maintain_audio_pitch{false};
};

using ClipPtr = std::shared_ptr<Clip>;

struct ComposeSequenceParams;
class Sequence;

class Clip {
 public:
  Clip(Sequence* s);
  ~Clip();
  ClipPtr copy(Sequence* s);

  bool IsActiveAt(long timecode);
  bool IsSelected(bool containing = true);

  const QColor& color() const;
  void set_color(int r, int g, int b);
  void set_color(const QColor& c);

  QColor display_color() const;
  int color_label() const;
  void set_color_label(int label);
  int* color_label_ptr();

  int loop_mode() const;
  void set_loop_mode(int mode);
  int* loop_mode_ptr();

  Media* media();
  FootageStream* media_stream();
  int media_stream_index();
  int media_width();
  int media_height();
  double media_frame_rate();
  long media_length();
  void set_media(Media* m, int s);

  bool enabled();
  void set_enabled(bool e);

  void move(ComboAction* ca, long iin, long iout, long iclip_in, int itrack, bool verify_transitions = true,
            bool relative = false);

  long clip_in(bool with_transition = false);
  void set_clip_in(long c);

  long timeline_in(bool with_transition = false);
  void set_timeline_in(long t);

  long timeline_out(bool with_transition = false);
  void set_timeline_out(long t);

  int track();
  void set_track(int t);

  bool reversed();
  void set_reversed(bool r);

  bool autoscaled();
  void set_autoscaled(bool b);

  double cached_frame_rate();
  void set_cached_frame_rate(double d);

  const QString& name();
  void set_name(const QString& s);

  const ClipSpeed& speed();
  void set_speed(const ClipSpeed& s);

  AVRational time_base();

  void reset_audio();
  void refresh();

  long length();

  void refactor_frame_rate(ComboAction* ca, double multiplier, bool change_timeline_points);
  Sequence* sequence;

  // markers
  QVector<Marker>& get_markers();

  // other variables (should be deep copied/duplicated in copy())
  int IndexOfEffect(Effect* e);
  QList<EffectPtr> effects;
  QVector<int> linked;
  TransitionPtr opening_transition;
  TransitionPtr closing_transition;

  // playback functions
  void Open();
  bool Cache(long playhead, bool scrubbing, QVector<Clip*>& nests, int playback_speed,
             bool nonblocking = false);
  bool Retrieve(QRhi* rhi, QRhiCommandBuffer* cb, ComposeSequenceParams* params);
  void Close(bool wait);
  bool IsOpen();

  bool UsesCacher();

  // temporary variables
  int load_id{0};
  bool undeletable{false};
  bool replaced{false};

  // caching functions
  QMutex state_change_lock;
  QMutex cache_lock;

  [[nodiscard]] bool NeedsCpuRgba() const;
  // True when the open cacher no longer fits the clip: ImageFlag effects added/removed (YUV vs RGBA pipeline), or
  // export started/ended or Use Proxies was toggled since Open() (original vs proxy file)
  [[nodiscard]] bool NeedsCacherReconfigure() const;
  // Whether the clip was opened during an export: its cacher then decodes the original media, never the proxy
  [[nodiscard]] bool OpenedForExport() const { return opened_for_export_; }
  // Whether Use Proxies was on when the clip was opened: its cacher then decodes the footage's proxy, if finished
  [[nodiscard]] bool OpenedWithProxies() const { return opened_with_proxies_; }

  // video playback variables (QRhi)
  void* fbo_rhi{nullptr};  // ClipRhiResources* — opaque to avoid circular includes
  QRhiTexture* cached_rhi_tex{nullptr};

  // YUV plane textures (uploaded per-frame, converted via yuv2rgb shader)
  QRhiTexture* yuv_tex_y{nullptr};
  QRhiTexture* yuv_tex_u{nullptr};
  QRhiTexture* yuv_tex_v{nullptr};
  QRhiTexture* yuv_converted_tex{nullptr};
  QRhiTextureRenderTarget* yuv_rt{nullptr};
  QRhiRenderPassDescriptor* yuv_rpd{nullptr};
  // Plane copies handed to the texture upload, kept across frames so steady-state decoding doesn't allocate.
  // Render thread only, except Close(), which frees them under the cacher queue lock that Retrieve() holds.
  QByteArray upload_staging[3];

  // RGBA texture (CPU path). Off OpenGL it is converted into yuv_converted_tex, the clip's texture on both paths
  QRhiTexture* rgba_tex{nullptr};

  long texture_frame{-1};

 private:
  // timeline variables (should be copied in copy())
  bool enabled_{true};
  long clip_in_{0};
  long timeline_in_{0};
  long timeline_out_{0};
  int track_{0};
  QString name_;
  Media* media_{nullptr};
  int media_stream_{0};
  ClipSpeed speed_;
  double cached_fr_{0};
  bool reverse_{false};
  bool autoscale_{true};

  Cacher cacher;
  std::atomic<long> cacher_frame{0};

  QVector<Marker> markers;
  QColor color_;
  int color_label_{0};
  int loop_mode_{kLoopNone};
  std::atomic<bool> open_{false};
  bool cacher_uses_rgba_{false};
  bool opened_for_export_{false};
  bool opened_with_proxies_{true};

  // reset_audio() with the nested sequences already being reset, to stop on a sequence that nests itself
  void reset_audio(QVector<Sequence*>& chain);

  // ---------------------------------------------------------------------------
  // Private helpers for Retrieve()
  // ---------------------------------------------------------------------------

  /**
   * @brief Collect RHI resources to delete on Close() into the given vector.
   *
   * Includes YUV plane textures, converted texture, render target, render pass
   * descriptor, and RGBA texture if present.
   */
  void collectRhiResourcesToDelete(QVector<QRhiResource*>& to_delete);

  /**
   * @brief GPU YUV→RGB path: create/upload YUV plane textures and run the conversion shader.
   *
   * Allocates plane textures lazily, uploads Y/U/V data from the decoded frame, then
   * dispatches the yuv2rgb.frag.qsb pass into yuv_converted_tex. Sets cached_rhi_tex.
   *
   * @return true on success
   */
  bool retrieveYuvGpuPath(QRhi* rhi, QRhiCommandBuffer* cb, ComposeSequenceParams* params, AVFrame* frame);

  /**
   * @brief CPU RGBA path: apply ImageFlag effects on CPU and upload result to rgba_tex.
   *
   * Allocates rgba_tex lazily, runs all enabled ImageFlag effects on the frame data, then uploads it. Off OpenGL, a
   * passthrough pass converts it into yuv_converted_tex with the YUV path's orientation (#83). Sets cached_rhi_tex.
   *
   * @return true on success
   */
  bool retrieveCpuRgbaPath(QRhi* rhi, QRhiCommandBuffer* cb, ComposeSequenceParams* params, AVFrame* frame);

  // Lazily create yuv_converted_tex and its render target (the conversion pass target of both decode paths)
  void ensureConvertedTarget(QRhi* rhi, int w, int h);
};

#endif  // CLIP_H
