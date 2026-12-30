/*
 * HeavenBench — Per-frame main loop
 *
 * Part of the Application implementation; see app/application.h.
 */
#include "app/application.h"
#include "app/trace_iteration.h"
#include "app/window_resolutions.h"

namespace heaven {

// ── Per-frame steps ─────────────────────────────────────────────
// main_loop() below sequences these in a fixed order; each step reads and
// writes Application state directly and keeps the original semantics.

// Deferred grass/entity creation belongs to startup, including the first
// accepted scene frame. Change capture epochs only between iterations, after
// every old CPU scope has closed.
void Application::begin_microprofile_runtime_epoch() {
    save_microprofile(*microprofile_.output_base + ".startup");
    micro_recorder_.begin_capture(static_cast<uint64_t>((microprofile_.seconds + 1.0) * 1e9));
    micro_recorder_.set_thread_name("Main");
    microprofile_runtime_started_ = true;
    microprofile_runtime_begin_ns_ = profile::Recorder::steady_now_ns();
    update_microprofile_metadata("runtime");
    bench_->set_microprofile_recording(true);
    const auto info = debug_sidebar_info();
    micro_recorder_.counter("Scene vertices total", static_cast<double>(info.vertices), "Scene totals");
    micro_recorder_.counter("Scene triangles total", static_cast<double>(info.triangles), "Scene totals");
    micro_recorder_.counter("Scene instances total", static_cast<double>(info.instance_count), "Scene totals");
    micro_recorder_.counter("Texture bytes selected", static_cast<double>(info.selected_texture_bytes), "Scene totals");
}

// Sample the frame delta (fixed-step during offline captures) and advance the
// application render clock.
float Application::advance_frame_clock(bool advance_capture) {
    float dt = stats_.begin_frame();
    if (capture_.output && !capture_.realtime) {
        dt = advance_capture ? 1.0f / capture_.fps : 0.0f;
        render_time_ = static_cast<double>(capture_presented_frames_ + 1) /
            static_cast<double>(capture_.fps);
        backend_->set_capture_time(static_cast<float>(render_time_));
    } else {
        render_time_ += static_cast<double>(dt);
    }
    return dt;
}

// Drain the SDL event queue: window resize, overlay capture, Escape/F6, the
// free-fly camera controls and (on Android) app lifecycle transitions.
void Application::poll_events(bool& running) {
#ifdef __ANDROID__
    bool& android_paused = loading_paused_;
    bool& android_resume_pending = loading_resume_pending_;
    PreviewFramePacer& preview_pacer = preview_pacer_;
#endif
    SDL_Event ev;
    while (SDL_PollEvent(&ev)) {
        if (ev.type == SDL_QUIT) running = false;
#if defined(_WIN32) && HEAVEN_HAS_DLSS
        if(ev.type==SDL_SYSWMEVENT && ev.syswm.msg &&
           ev.syswm.msg->subsystem==SDL_SYSWM_WINDOWS)
            backend_->native_window_message(ev.syswm.msg->msg.win.msg);
#endif

#ifdef __ANDROID__
        // SDL delivers the pause events before its default Android
        // event pump blocks. Invalidate a scored run and submit no
        // more frames while the app is paused.
        if (ev.type == SDL_APP_WILLENTERBACKGROUND) {
            preview_pacer.reset();
            submission_retry_.reset();
            android_paused = true;
            android_resume_pending = false;
            if (bench_->is_running()) {
                cancel_active_benchmark();
                std::fprintf(
                    stderr,
                    "Benchmark cancelled: Android app entered "
                    "the background.\n");
            }
            benchmark_config_snapshot_.reset();
            perf_frame_times_.clear();
            perf_timing_sum_ = {};
            perf_timing_samples_ = 0;
            perf_gpu_ms_sum_ = 0.0;
            perf_gpu_samples_ = 0;
            continue;
        }
        if (ev.type == SDL_APP_DIDENTERFOREGROUND) {
            preview_pacer.reset();
            submission_retry_.reset();
            // surfaceCreated replaces SDL's ANativeWindow before
            // nativeResume signals this event. Recreate after the
            // entire event batch, even when its extent is unchanged.
            android_paused = true;
            android_resume_pending = true;
            continue;
        }
        if (android_paused) continue;
#endif

        // Keep the cached drawable size and the swap chain in sync with
        // the actual window size on any resize (an in-UI resolution
        // apply, a fullscreen toggle's async resize, or a
        // window-manager resize). Only acts on a real change, so the
        // direct resize already done by rebuildFromActiveConfig is not
        // redundantly repeated here.
        if (ev.type == SDL_WINDOWEVENT &&
            (ev.window.event == SDL_WINDOWEVENT_SIZE_CHANGED ||
             ev.window.event == SDL_WINDOWEVENT_RESIZED)) {
            int logical_w = 0, logical_h = 0;
            SDL_GetWindowSize(window_.window, &logical_w, &logical_h);
            int dw = window_.width, dh = window_.height;
            get_drawable_size(window_.window, dw, dh);
            std::printf("Window: resize event client=%dx%d drawable=%dx%d\n",
                        logical_w, logical_h, dw, dh);
            if (dw > 0 && dh > 0 &&
                (dw != window_.width || dh != window_.height)) {
#ifdef __ANDROID__
                preview_pacer.reset();
                // A scored run must keep one Surface extent throughout.
                // Discard it before submitting a differently sized frame,
                // then let an idle run request the new Android extent.
                if (bench_->is_running()) {
                    cancel_active_benchmark();
                    std::fprintf(
                        stderr,
                        "Benchmark cancelled: Android surface changed "
                        "from %dx%d to %dx%d.\n",
                        window_.width, window_.height, dw, dh);
                }
                config_.width = dw;
                config_.height = dh;
                working_config_.width = dw;
                working_config_.height = dh;
                config_ui_.dirty = is_dirty(working_config_, config_);
                overlay_ui_.set_available_resolutions(
                    gather_window_resolutions(window_.window));
#endif
                window_.width  = dw;
                window_.height = dh;
                backend_->resize(dw, dh);
                submission_retry_.reset();
            }
        }

        // Offer every event to the overlay first so ImGui can capture
        // input destined for its widgets.
        bool consumed = backend_->overlay_handle_event(&ev);

        // Dismiss Credits before applying the usual benchmark control.
        // Outside that dialog, Escape still cancels a run or quits,
        // regardless of ImGui capture or suppressed free-fly input.
        if (ev.type == SDL_KEYDOWN && ev.key.keysym.sym == SDLK_ESCAPE) {
            if (ev.key.repeat) continue;
            if (overlay_ui_.dismiss_credits()) continue;
            if (bench_->is_running()) cancel_active_benchmark();
            else running = false;
            continue;
        }
        if (ev.type == SDL_KEYDOWN && ev.key.keysym.sym == SDLK_F6 && !ev.key.repeat) {
            const auto consumed_ns = input_response_ ? InputResponseRecorder::now_ns() : 0;
            overlay_ui_.toggle_microprofiler();
            if (input_response_) static_cast<void>(input_response_->record(InputResponseKind::UiToggle,
                consumed_ns, overlay_ui_.microprofiler_open() ? 1.0 : 0.0));
            continue;
        }

        // ImGui ate this event — do not let it fall through to the
        // camera/app handling.
        if (consumed || capture_.output || capture_.profile_output) continue;

        // Fall-through: free-fly camera / app input. Suppressed while a
        // run is active so the authored path is never perturbed

        if (!bench_->is_running()) {
            // B is a convenience manual start; --benchmark handles
            // auto-start separately. This preserves the documented
            // control. request_start() logs and refuses if assets or
            // pacing are unusable.
            if (ev.type == SDL_KEYDOWN && ev.key.keysym.sym == SDLK_b)
                request_benchmark_start();
            // C toggles camera collision (free-fly noclip when off).
            if (ev.type == SDL_KEYDOWN && ev.key.keysym.sym == SDLK_c) {
                camera_collision_.set_enabled(!camera_collision_.enabled());
                std::printf("Camera collision: %s\n",
                            camera_collision_.enabled() ? "ON" : "OFF");
            }
            // Free-fly look is a hold-to-engage action so the OS cursor
            // stays free for the overlay menu the rest of the time.
            // Holding the right mouse button locks + hides the cursor
            // (relative mode) and feeds motion to the camera; releasing
            // it frees the cursor again.
            if (ev.type == SDL_MOUSEBUTTONDOWN &&
                ev.button.button == SDL_BUTTON_RIGHT) {
                mouse_look_ = true;
                SDL_SetRelativeMouseMode(SDL_TRUE);
            }
            if (ev.type == SDL_MOUSEBUTTONUP &&
                ev.button.button == SDL_BUTTON_RIGHT) {
                mouse_look_ = false;
                SDL_SetRelativeMouseMode(SDL_FALSE);
            }
            if (ev.type == SDL_MOUSEMOTION && mouse_look_) {
                const auto consumed_ns = input_response_ ? InputResponseRecorder::now_ns() : 0;
                const auto old_yaw = camera_.yaw;
                const auto old_pitch = camera_.pitch;
                camera_.process_mouse(static_cast<float>(ev.motion.xrel),
                                      static_cast<float>(ev.motion.yrel));
                if (input_response_ && (old_yaw != camera_.yaw || old_pitch != camera_.pitch))
                    static_cast<void>(input_response_->record(InputResponseKind::CameraLook,
                        consumed_ns, camera_.yaw, camera_.pitch));
            }
        }
    }
}

#ifdef __ANDROID__
// Recreate the swap chain once the Activity has handed SDL a new Surface.
// Returns false while the Surface is not ready (the frame is skipped).
bool Application::resume_android_surface() {
    if (!loading_resume_pending_) return false;

    int dw = 0;
    int dh = 0;
    get_drawable_size(window_.window, dw, dh);
    SDL_SysWMinfo native_info{};
    SDL_VERSION(&native_info.version);
    if (dw <= 0 || dh <= 0 ||
        SDL_GetWindowWMInfo(window_.window, &native_info) != SDL_TRUE ||
        native_info.subsystem != SDL_SYSWM_ANDROID ||
        native_info.info.android.window == nullptr) {
        // The normal SDL path resumes only after Surface readiness.
        // If it is not ready yet, retain the paused state and let
        // the next SDL pump process lifecycle events before retry.
        SDL_Delay(10);
        return false;
    }

    backend_->resize(dw, dh);
    submission_retry_.reset();
    window_.width = dw;
    window_.height = dh;
    config_.width = dw;
    config_.height = dh;
    working_config_.width = dw;
    working_config_.height = dh;
    config_ui_.dirty = is_dirty(working_config_, config_);
    overlay_ui_.set_available_resolutions(
        gather_window_resolutions(window_.window));
    loading_resume_pending_ = false;
    loading_paused_ = false;
    std::printf("Android: resumed with recreated Surface %dx%d.\n",
                dw, dh);
    return true;
}
#endif

// A run takes over the camera; otherwise apply free-fly input, then advance
// the benchmark state machine and any diagnostic capture camera motion.
// Returns whether a benchmark run was active at the start of this frame.
bool Application::update_camera_and_playback(float dt) {
    // A run takes over the camera: drop any held free-fly look so the
    // cursor is freed for the overlay (the run ignores look input
    // anyway) and the menu / result report stay clickable.
    if (bench_->is_running() && mouse_look_) {
        mouse_look_ = false;
        SDL_SetRelativeMouseMode(SDL_FALSE);
    }

    // Free-fly keyboard movement is gated off while a run drives the
    // camera.
    if (!bench_->is_running() && !capture_.output && !capture_.profile_output)
        camera_.process_keys(SDL_GetKeyboardState(nullptr), dt);

    // Advance the benchmark state machine. While Running it advances the
    // playback clock 1:1, updates the scene index, and drives the camera
    // along the authored path. Stats are committed below only after
    // Filament accepts the frame; in every other state this leaves the
    // camera untouched.
    const bool was_running = bench_->is_running();
    if (!was_running) {
        // Authored DOF belongs to camera-track playback. Clear the
        // previous path sample as soon as the run is no longer active
        // so free-fly mode returns to the configured physical-camera
        // behavior instead of retaining the final benchmark focus.
        if (!capture_.tour_time) camera_.authored_dof = {};
    }
    bench_->tick(
        capture_.output && !capture_.realtime
            ? dt : stats_.raw_frame_delta(),
        camera_, /*record_as_presented=*/false);
    if (capture_.tour_motion) {
        const float time = capture_tour_time();
        camera_path_.apply_clamped(time, camera_);
        config_.time_of_day = camera_path_.time_of_day_clamped(time, config_.time_of_day);
        if (capture_.fov_explicit) camera_.fov = capture_.fov;
    }
    if (capture_.camera_to) {
        const auto sample = sample_capture_camera_motion(*capture_.camera_pose, *capture_.camera_to,
            static_cast<std::uint64_t>(capture_presented_frames_),
            static_cast<std::uint64_t>(capture_.frames + capture_.count - 1));
        if (!sample) throw std::logic_error("Invalid diagnostic camera motion after CLI validation");
        const auto& pose = sample->pose;
        camera_.position = {pose[0], pose[1], pose[2]};
        camera_.yaw = pose[3];
        camera_.pitch = pose[4];
        camera_.fov = capture_.fov;
    }
    return was_running;
}

// Animate floating islands / rocks, keep collision and bridge ropes in sync
// and move the authored lights attached to floating groups.
void Application::animate_floating_scene(float dt, const glm::vec3& prev_cam_pos) {
    // Animate floating islands (sine wave bobbing).
    // Also build per-group Z offset map for bridge endpoint updates.

    // While a benchmark run is driving the authored camera path the
    // islands (and the rocks/bridges/lights anchored to them) are
    // frozen at their rest positions: the run must compare frame rates
    // against a deterministic, motionless scene, so we snap every
    // floating group back to z_offset = 0 and leave it there until the
    // run completes. Free-fly mode keeps the bobbing animation.
    const bool freeze_floating = bench_->is_running() ||
        (capture_.output && !capture_.floating_motion);
    // Reuse the group-offset map across frames (cleared on scene reload) so
    // steady-state frames update existing nodes in place without allocating.
    auto& group_offsets = group_offsets_scratch_;
    moving_instance_indices_.clear();
    for (auto& fi : scene_.floating_islands) {
        float z_offset = 0.0f;
        if (!freeze_floating) {
            const double time = render_time_ * static_cast<double>(fi.speed);
            z_offset = fi.amplitude - static_cast<float>(std::cos(time)) * fi.amplitude;
        }
        glm::mat4 anim = glm::translate(glm::mat4(1.0f), glm::vec3(0.0f, 0.0f, z_offset));
        const glm::mat4 next_transform = anim * fi.base_transform;
        if (scene_.instances[fi.instance_index].transform != next_transform) {
            scene_.instances[fi.instance_index].transform = next_transform;
            moving_instance_indices_.push_back(fi.instance_index);
        }
        // Store the offset for this group (all islands in same group have same params)
        group_offsets[fi.group] = z_offset;
    }

    // Animate small floating rocks (`stone_noise` WorldExpression).
    // The original script overwrites each stone's parent
    // ObjectDummy Z every tick:

    //     dummy.z = sin(time*0.5 + seed) * 6 * sin(seed)

    // where `seed = dummy.x*13 + dummy.y` is fixed per
    // stone. The rendered mesh then sits at `child_local_z`
    // above/below the dummy (some rocks are 30+ metres off
    // their dummy on the Z axis), so we add that offset
    // back when computing the world-space Z. Without it
    // every rock collapses to ±5m around z=0 and clips
    // straight into the islands.
    for (auto& sa : scene_.stone_anims) {
        float dummy_z = 0.0f;
        if (!freeze_floating) {
            dummy_z = static_cast<float>(
                          std::sin(render_time_ * static_cast<double>(sa.speed) +
                                   static_cast<double>(sa.seed)))
                    * sa.amplitude * std::sin(sa.seed);
        }
        glm::mat4 m = sa.base_transform;
        m[3].z = dummy_z + sa.child_local_z;
        if (scene_.instances[sa.instance_index].transform != m) {
            scene_.instances[sa.instance_index].transform = m;
            moving_instance_indices_.push_back(sa.instance_index);
        }
    }

    // Keep the collision world's moving bodies (floating
    // islands, stones) in sync with their animated transforms
    // every frame, regardless of mode, so the cost is
    // represented in benchmark numbers and the world is
    // always correct. The actual collide-and-slide of the
    // camera only runs in free-fly mode — the authored
    // benchmark camera path is known-good and must not be
    // perturbed.
    if (camera_collision_.enabled()) {
        profile::Scope collision_scope("Synchronize camera collision", "Simulation");
        camera_collision_.update_moving(scene_.instances,
                                        moving_instance_indices_,
                                        camera_.position);
    }
    if (!bench_->is_running() && camera_collision_.enabled()) {
        profile::Scope collision_scope("Resolve camera collision", "Simulation");
        camera_.position =
            camera_collision_.resolve(prev_cam_pos, camera_.position);
    }


    // Simulate bridge rope chains with per-group endpoint offsets
    if (scene_.bridge_system.update(dt, group_offsets)) {
        profile::Scope rope_scope("Apply rope simulation", "Simulation");
        scene_.bridge_system.apply_to_instances(
            scene_.instances, &moving_instance_indices_);
    }

    std::sort(moving_instance_indices_.begin(),
              moving_instance_indices_.end());
    moving_instance_indices_.erase(
        std::unique(moving_instance_indices_.begin(),
                    moving_instance_indices_.end()),
        moving_instance_indices_.end());

    // Translate authored scene lights with their floating group's
    // Z offset. Backends that don't support point/spot lights see
    // a no-op default. Convert the std::map to a flat
    // pair-vector so the backend doesn't need to depend on <map>.
    if (!group_offsets.empty()) {
        auto& off_pairs = floating_light_offsets_scratch_;
        off_pairs.clear();
        off_pairs.reserve(group_offsets.size());
        for (const auto& [g, z] : group_offsets) off_pairs.emplace_back(g, z);
        if (off_pairs != last_floating_light_offsets_) {
            backend_->update_floating_lights(off_pairs);
            last_floating_light_offsets_ = off_pairs;
        }
    }
}

void Application::animate_skinned_meshes() {
    // Animate skinned meshes (mill wings, propeller, weathercock, gears).

    // Per-frame CPU skinning is the hot path's most expensive
    // step (lab_tourbines alone is ~12k tessellated vertices,
    // ~500us/frame to skin). The underlying animation is 30 fps
    // — re-skinning every render frame at 1500+ fps is pure
    // waste. Skip the work when frame_f hasn't advanced enough
    // for the new pose to differ visibly from the cached one.

    // The threshold is in source frames; with `kReskinThreshold
    // = 0.05` we re-skin at most 30/0.05/30 = 20 times per
    // source-frame advance, i.e. ~600 Hz update rate. Plenty
    // smooth for monitor refresh, ~5x cheaper than per-frame.
    constexpr float kReskinThreshold = 0.05f;
    // GPU skinning (default ON) skins each Animated_Object on the
    // GPU from a static rest-pose buffer and per-frame bone
    // matrices, so the per-frame CPU linear-blend skin, vertex
    // re-upload, and tangent recompute are all eliminated
    // With --no-gpu-skinning the existing CPU
    // path runs byte-for-byte unchanged.
    const bool gpu_skinning = config_.features.gpu_skinning;
    for (auto& anim : scene_.animated) {
        // Guard against a zero frame count: fmod by zero is
        // undefined (NaN). A skinned mesh with no animation
        // frames can never advance, so pin it to frame 0. For
        // any num_frames > 0 this is identical to the bare
        // fmod computation. The SAME frame_f drives both the
        // GPU and CPU paths, so the interpolated pose per
        // wall-clock time is identical.
        float frame_f = anim.smesh.num_frames > 0
            ? static_cast<float>(std::fmod(
                  render_time_ * static_cast<double>(anim.anim_speed),
                  static_cast<double>(anim.smesh.num_frames)))
            : 0.0f;
        auto& gpu_mesh = scene_.gpu_meshes[anim.mesh_index];

        // Resolve the per-object GPU-skinning decision once, after the
        // persistent scene is built. When GPU
        // skinning is requested globally, an Animated_Object whose
        // skinned upload/enable did not take effect (e.g. its bone
        // count exceeded Filament's 255-bone limit) has no
        // skinning-enabled renderable and would freeze at its rest pose
        // on the GPU branch — it must animate through the
        // CPU_Skinning_Path instead. The backend reports
        // std::nullopt until the scene exists, so we defer skinning that
        // object for the frame; once resolved the choice is cached and a
        // one-time diagnostic is emitted on fallback. With
        // --no-gpu-skinning this block is skipped entirely and the CPU
        // path below runs byte-for-byte unchanged.
        bool use_gpu_skin = false;
        if (gpu_skinning) {
            if (!anim.gpu_skin_resolved) {
                auto active = backend_->gpu_skinning_active(anim.mesh_index);
                if (!active) {
                    // Scene not built yet — decide on a later frame.
                    continue;
                }
                anim.gpu_skin_resolved = true;
                anim.gpu_skin_active   = *active;
                if (!anim.gpu_skin_active) {
                    std::fprintf(stderr,
                        "  GPU skinning unavailable for animated mesh "
                        "'%s' (index %d) — falling back to CPU skinning "
                        "for this object\n",
                        anim.smesh.name.c_str(), anim.mesh_index);
                }
            }
            use_gpu_skin = anim.gpu_skin_active;
        }

        if (use_gpu_skin) {
            // GPU skinning path: compute the per-bone matrices
            // for the interpolated frame once per object (≤6
            // bones — cheap) and push them to the renderable via
            // setBones. No skin_interpolated / update_mesh_vertices
            // for Animated_Objects.

            // Retain the high-FPS re-skin throttle: the animation
            // is authored at 30 fps, so only recompute and push
            // bones once frame_f has advanced past the threshold
            // (or wrapped). The throttle is optional for the
            // matrix path but keeps per-frame CPU work minimal.
            if (!anim.last_frame_f.empty()) {
                float prev = anim.last_frame_f[0];
                float delta = std::abs(frame_f - prev);
                bool wrapped = delta > static_cast<float>(anim.smesh.num_frames) * 0.5f;
                if (!wrapped && delta < kReskinThreshold) continue;
            }
            auto mats = anim.smesh.bone_matrices_interpolated(frame_f);
            auto ub = backend_->update_skinned_bones(anim.mesh_index, mats);
            if (!ub) {
                std::fprintf(stderr,
                    "skinned bone update skipped: %s\n",
                    ub.error().message.c_str());
            } else {
                // Record the pushed frame so the throttle has a
                // reference for the next frame's delta.
                for (auto& f : anim.last_frame_f) f = frame_f;
            }
            continue;
        }

        // CPU skinning path: runs when GPU skinning is disabled
        // (--no-gpu-skinning) OR when this specific Animated_Object
        // fell back from GPU skinning. The object was
        // uploaded via upload_skinned (rest-pose buffer 0 in the PosUV
        // layout), so update_mesh_vertices re-uploads the CPU-skinned
        // positions into that same buffer with a matching vertex count.
        for (size_t si = 0; si < anim.smesh.surfaces.size() && si < gpu_mesh.surfaces.size(); si++) {
            // Skip if the cached upload still represents this
            // frame_f closely enough. The wraparound check
            // forces a re-skin when the animation cycle wraps
            // (frame_f jumps from ~num_frames back to ~0).
            if (si < anim.last_frame_f.size()) {
                float prev = anim.last_frame_f[si];
                float delta = std::abs(frame_f - prev);
                bool wrapped = delta > static_cast<float>(anim.smesh.num_frames) * 0.5f;
                if (!wrapped && delta < kReskinThreshold) continue;
            }
            auto skinned = anim.smesh.skin_interpolated(static_cast<int>(si), frame_f);
            if (!skinned.empty()) {
                auto uv = backend_->update_mesh_vertices(
                    gpu_mesh.surfaces[si].handle,
                    skinned.data(),
                    static_cast<uint32_t>(skinned.size()));
                if (!uv) {
                    std::fprintf(stderr,
                        "skinned re-upload skipped: %s\n",
                        uv.error().message.c_str());
                } else if (si < anim.last_frame_f.size()) {
                    anim.last_frame_f[si] = frame_f;
                }
            }
        }
    }
}

void Application::simulate_cloth(float dt) {
    // Step cloth bodies (flags). Particles are authored
    // in body-local space; the GpuMesh's instance transform
    // converts local → world at render time, so we push
    // particle positions directly without any extra
    // transform.
    for (auto& cloth : scene_.cloths) {
        bool stepped = step_cloth(cloth, dt, static_cast<float>(render_time_));
        // At 3000 FPS the simulator only ticks every ~50
        // render frames; only re-upload the vertex buffer
        // when something actually changed.
        if (!stepped) continue;
        static thread_local std::vector<Vertex> tmp;
        emit_vertices(cloth, tmp);
        if (cloth.mesh_index >= 0 &&
            static_cast<std::size_t>(cloth.mesh_index) <
                scene_.gpu_meshes.size()) {
            auto& gm = scene_.gpu_meshes[cloth.mesh_index];
            if (!gm.surfaces.empty() && !tmp.empty()) {
                // Lets the backend rebuild UV-aligned tangents for the deformed
                // cloth (idempotent after the first call).
                backend_->set_deformable_surface_topology(
                    gm.surfaces[0].handle, cloth.bind_indices);
                auto uv = backend_->update_mesh_vertices(
                    gm.surfaces[0].handle,
                    tmp.data(),
                    static_cast<uint32_t>(tmp.size()));
                if (!uv) {
                    std::fprintf(stderr,
                        "cloth re-upload skipped: %s\n",
                        uv.error().message.c_str());
                }
            }
        }
    }

    // Wind debug arrows — one per cloth body, pointing in
    // world-space along the authored wind vector. Lets us
    // verify visually that the simulation sees the right
    // direction. Each arrow's length is wind speed in
    // metres × an extra visualisation factor so it shows
    // up clearly in the scene.
    if (config_.wind_debug && !scene_.cloths.empty()) {
        std::vector<IRhiBackend::WindArrow> arrows;
        arrows.reserve(scene_.cloths.size());
        constexpr float kArrowScale = 0.5f;  // 1 m/s wind = 0.5 m arrow
        for (const auto& cloth : scene_.cloths) {
            if (cloth.mesh_index < 0 ||
                static_cast<std::size_t>(cloth.mesh_index) >=
                    scene_.instances.size()) {
                continue;
            }
            // Anchor centroid in body-local space.
            glm::vec3 anc(0);
            int n = 0;
            for (int idx : cloth.anchor_idx) {
                if (idx < 0 ||
                    static_cast<std::size_t>(idx) >=
                        cloth.rest_pos.size()) {
                    continue;
                }
                anc += cloth.rest_pos[idx]; n++;
            }
            if (n > 0) {
                anc /= static_cast<float>(n);
            }
            // Convert body-local anchor centroid to world
            // via the cloth instance's transform. The
            // ClothBody stores `world_transform` set at
            // load time — but flags are static-pole bound
            // (no per-frame instance movement), so this
            // is fine.
            glm::vec4 world_anchor =
                cloth.world_transform * glm::vec4(anc, 1.0f);
            IRhiBackend::WindArrow a;
            a.origin    = glm::vec3(world_anchor);
            a.direction = cloth.wind_velocity_world * kArrowScale;
            arrows.push_back(a);
        }
        backend_->set_wind_debug_arrows(arrows);
    }
}

void Application::prepare_frame_lighting(float dt, bool was_running) {
    // Advance the persistent weather state, then derive this frame's
    // lighting from it. The WeatherState constructor (in init()) already
    // applied config.weather.rain_intensity, so the main loop only needs
    // to advance the dry-down transition. `dt` (from stats_.begin_frame())
    // is the same frame-rate-independent wall-clock delta that drives
    // every other animated system in this loop, so an in-progress dry-down
    // completes in the same elapsed time at any frame rate.
    weather_.advance(dt);

    // Push the base time-of-day lighting through the overcast tint so
    // sun intensity, sky, and ambient all shift toward stormy together
    // with the precipitation, wetness, and fog responses.
    // At rain intensity 0 overcast_lighting returns the base unchanged,
    // preserving the Shipping_Look. The base is recomputed fresh
    // each frame so the tint is never applied on top of itself.
    const float frame_time_of_day = was_running
        ? bench_->time_of_day(config_.time_of_day)
        : config_.time_of_day;
    lighting_ = weather_.overcast_lighting(
        lighting_for_time_of_day(frame_time_of_day));

    // A score must represent the requested drawable resolution.
    // Synchronize the backend immediately before submission so the
    // first through last measured frames have adaptive resolution off.
    backend_->set_benchmark_measurement(was_running);
    if (capture_.output && !capture_requested_ &&
        capture_presented_frames_ + 1 == capture_.frames + capture_index_) {
        auto requested = backend_->request_screenshot(capture_path());
        if (!requested) throw std::runtime_error(requested.error().message);
        capture_requested_ = true;
        if (capture_.camera_to) {
            capture_camera_sample_ = sample_capture_camera_motion(*capture_.camera_pose, *capture_.camera_to,
                static_cast<std::uint64_t>(capture_presented_frames_),
                static_cast<std::uint64_t>(capture_.frames + capture_.count - 1));
        }
    }
}

FrameResult Application::render_scene_frame(const profile::Context& trace_context) {
    // Material resolver lambda — captures backend for texture loading
    auto resolver = [this](const std::string& mesh_path,
                           const std::string& surface_name) -> GpuMaterial {
        return resolve_scene_material(mesh_path, surface_name, config_);
    };

    // The overlay draw callback (set in init) runs inside render_frame
    // and writes this frame's intents into last_intents_. Reset it first
    // so a disabled overlay (callback never runs) leaves no stale intent.
    last_intents_ = OverlayIntents{};

    // Drive the frame with the one persistent weather state: overcast
    // lighting (above), the fog-density override and wetness/precipitation
    // responses (inside the backend / features) all read this same state.
    tonemap_.bloom_strength = config_.bloom_strength;
    backend_->end_application_simulation();
    auto submission_context = trace_context;
    submission_context.submission_id = microprofile_submission_id_ + 1;
    backend_->set_trace_frame_context(submission_context);
    if (input_response_) {
        input_response_->set_response_state(overlay_ui_.microprofiler_open(), camera_.yaw, camera_.pitch);
        backend_->set_input_response_context(input_response_.get(),
            trace_context.attempt_id, submission_context.submission_id);
    }
    const FrameResult frame_result = backend_->render_frame(
        scene_.instances, moving_instance_indices_, scene_.gpu_meshes,
        resolver, camera_, lighting_, weather_, tonemap_,
        window_.width, window_.height);
    if (input_response_ && frame_result.presented) {
        input_response_->frontend_complete(submission_context.submission_id,
            InputResponseRecorder::now_ns());
        if (!input_response_ready_) {
            input_response_ready_ = true;
            std::printf("Software input response ready: first real frame accepted\n");
            std::fflush(stdout);
        }
    }
    latest_frame_timings_ = frame_result.timings;
    submission_retry_.observe_gpu_ms(frame_result.timings.gpu_ms);
    if (frame_result.presented) microprofile_scene_ready_ = true;
    return frame_result;
}

// Commit capture, statistics, hardware telemetry and benchmark accounting for
// the frame Filament just accepted (or rejected).
void Application::record_frame_statistics(const FrameResult& frame_result, bool was_running,
                                          bool& advance_capture, bool& running) {
    if (capture_.output) {
        advance_capture = frame_result.presented;
        if (frame_result.presented) ++capture_presented_frames_;
        if (capture_requested_) {
            auto complete = backend_->screenshot_complete();
            if (!complete) throw std::runtime_error(complete.error().message);
            if (*complete) {
                finish_capture();
                if (capture_finished_) running = false;
            }
        }
    }
    // Filament presents internally via endFrame() — no
    // explicit swap_buffers call needed.
    const float presented_interval = frame_result.presented
        ? stats_.record_presented_frame()
        : 0.0f;
    config_ui_.frame_generation = backend_->frame_generation_status();
    bench_->set_frame_generation_status(config_ui_.frame_generation);
    config_ui_.variable_rate_shading = backend_->variable_rate_shading_status();
    bench_->set_variable_rate_shading_status(config_ui_.variable_rate_shading);
    // Keep hardware polling far out of the hot path: the accepted-frame
    // statistics tick at most once per second, which is also a useful
    // cadence for DRM sensors and Vulkan heap-budget estimates.
    if (stats_.fps_updated()) {
        active_gpu_telemetry_ = backend_->gpu_telemetry();
        record_hardware_telemetry();
        const bool new_hardware_sample = !hardware_sample_seen_ ||
            active_gpu_telemetry_.sample_monotonic_ns != last_hardware_sample_ns_;
        if (new_hardware_sample) {
            hardware_sample_seen_ = true;
            last_hardware_sample_ns_ = active_gpu_telemetry_.sample_monotonic_ns;
            if (capture_.profile_output) {
                if (profile_hardware_samples_.size() < 16384) {
                    profile_hardware_samples_.push_back(hardware_telemetry_metadata());
                } else {
                    ++profile_hardware_samples_dropped_;
                }
            }
        }
    }

    if (capture_.profile_output && frame_result.presented && presented_interval > 0.0f) {
        if (record_profile_frame(*capture_.profile_output, presented_interval, frame_result.timings)) running = false;
    }

    // Benchmark throughput is based on frames accepted by Filament,
    // not loop iterations. BenchmarkStats measures the wall-clock
    // interval directly between accepted endFrame completions, so
    // rejected beginFrame attempts and long hitches are included
    // without the simulation-delta clamp distorting the score.
    if (was_running) {
        if (frame_result.presented && presented_interval > 0.0f) {
            if (bench_->will_complete_on_present()) {
                bench_->set_gpu_benchmark_times(
                    backend_->finalize_benchmark_gpu_times());
                bench_->set_frame_generation_status(backend_->frame_generation_status());
                bench_->set_variable_rate_shading_status(backend_->variable_rate_shading_status());
            }
            bench_->record_presented_frame(
                presented_interval);
            perf_frame_times_.push_back(presented_interval);
            perf_timing_sum_.camera_ms += frame_result.timings.camera_ms;
            perf_timing_sum_.scene_sync_ms += frame_result.timings.scene_sync_ms;
            perf_timing_sum_.feature_ms += frame_result.timings.feature_ms;
            perf_timing_sum_.render_submit_ms +=
                frame_result.timings.render_submit_ms;
            if (frame_result.timings.gpu_ms >= 0.0) {
                perf_gpu_ms_sum_ += frame_result.timings.gpu_ms;
                ++perf_gpu_samples_;
            }
            ++perf_timing_samples_;
        }
    }
    if (was_running && !bench_->is_running()) {
        if (bench_->state() == BenchmarkState::Complete) {
            save_completed_benchmark_report();
        }
        report_perf_window();
        if (const char* exit_once =
                std::getenv("HEAVEN_BENCHMARK_EXIT");
            exit_once && std::strcmp(exit_once, "0") != 0) {
            running = false;
        }
    }
}

void Application::apply_overlay_intents(bool& running) {
    // Apply the overlay intents captured during the draw callback. Quit
    // is honoured BEFORE start so a simultaneous quit+start quits without
    // beginning a run. dismiss/start map onto the
    // state machine; Cancel is available in the toolbar during playback.
    if (last_intents_.quit) {
        running = false;
    } else if (last_intents_.cancel) {
        cancel_active_benchmark();
    } else if (last_intents_.dismiss_result) {
        bench_->dismiss_result();
    } else if (last_intents_.start_benchmark) {
        request_benchmark_start();
    }
}

void Application::service_microprofile_export(bool& running) {
    if (micro_recorder_.active() && (window_.width != microprofile_resolution_width_ ||
            window_.height != microprofile_resolution_height_)) {
        microprofile_configuration_changed();
        microprofile_resolution_width_ = window_.width;
        microprofile_resolution_height_ = window_.height;
    }
    if (microprofile_.output_base && microprofile_runtime_started_ && !microprofile_finished_) {
        const auto now = profile::Recorder::steady_now_ns();
        if (microprofile_capture_stop_ns_ == 0 &&
            now - microprofile_runtime_begin_ns_ >= static_cast<uint64_t>(microprofile_.seconds * 1e9)) {
            micro_recorder_.set_active(false);
            bench_->set_microprofile_recording(false);
            microprofile_capture_stop_ns_ = now;
        }
        // Keep rendering and servicing input during a bounded query
        // drain. No query wait, finish, readback, or GPU flush is added.
        const auto export_status = micro_writer_.status();
        const auto export_state = export_status.state;
        if (export_state == profile::ReportState::Error) {
            microprofile_export_error_ = true;
            microprofile_export_error_message_ = export_status.error;
        }
        if (microprofile_capture_stop_ns_ != 0 && now - microprofile_capture_stop_ns_ >= 500'000'000ull &&
            export_state != profile::ReportState::Queued && export_state != profile::ReportState::Writing) {
            save_microprofile(*microprofile_.output_base);
            microprofile_finished_ = true;
            if (!capture_.output && !capture_.profile_output && !bench_->is_running()) running = false;
        }
    }
}

// ── Main loop ───────────────────────────────────────────────────

void Application::main_loop() {
    bool running = true;
    bool printed_tex_stats = false;
    bool advance_capture = true;

    while (running) {
        if (exit_requested_) break;
        if (microprofile_start_requested_) {
            microprofile_start_requested_ = false;
            micro_recorder_.begin_capture(microprofile_history_ns_);
            update_microprofile_metadata("runtime");
            bench_->set_microprofile_recording(true);
        }
        if (microprofile_.output_base && microprofile_scene_ready_ && !microprofile_runtime_started_) {
            begin_microprofile_runtime_epoch();
        }
        profile::Context trace_context{++microprofile_attempt_id_, 0, 0, 0, 0, micro_recorder_.session_id()};
        profile::ContextScope iteration_context(micro_recorder_, trace_context);
        TraceIteration trace_iteration(micro_recorder_, trace_context);
        profile::Scope frame_scope("Main loop", "Frame");
        std::optional<profile::Scope> task_scope;
        task_scope.emplace("Preview pacing", "Wait");
#ifdef __ANDROID__
        // Pace submissions before sampling the frame clock, so raw wall
        // time includes the wait. Scored/capture/profile paths never wait.
        const bool pace_preview = preview_pacing_allowed(
            bench_->is_running(), capture_.output.has_value(),
            capture_.profile_output.has_value(), loading_paused_);
        for (auto wait = preview_pacer_.wait_before_frame(
                 PreviewFramePacer::Clock::now(),
                 config_.android_preview_fps, pace_preview);
             wait > PreviewFramePacer::Clock::duration::zero();
             wait = preview_pacer_.wait_before_frame(
                 PreviewFramePacer::Clock::now(),
                 config_.android_preview_fps, pace_preview)) {
            SDL_Delay(static_cast<Uint32>(
                std::chrono::ceil<std::chrono::milliseconds>(wait).count()));
        }
#endif
        task_scope.reset();
        task_scope.emplace("Frame clock and input", "Input");
        backend_->begin_application_frame(trace_context.attempt_id);
#if defined(_WIN32) && HEAVEN_HAS_DLSS
        SDL_EventState(SDL_SYSWMEVENT, config_.frame_generation==FrameGenerationMode::Dlss ? SDL_ENABLE : SDL_DISABLE);
#endif
        const float dt = advance_frame_clock(advance_capture);

        // Begin the overlay's ImGui frame before polling input so the
        // helper has up-to-date display size and delta, and so events can be
        // routed into ImGui IO this frame.
        backend_->overlay_begin_frame(dt, window_.width, window_.height);
        poll_events(running);

#ifdef __ANDROID__
        if (loading_paused_) {
            if (!running) break;
            if (!resume_android_surface()) continue;
        }
#endif

        task_scope.reset();
        task_scope.emplace("Camera and benchmark playback", "Simulation");
        // Capture the pre-input position so we can resolve the free-fly
        // movement against the collision world below.
        const glm::vec3 prev_cam_pos = camera_.position;
        const bool was_running = update_camera_and_playback(dt);

        task_scope.reset();
        task_scope.emplace("Floating islands and bridges", "Simulation");
        animate_floating_scene(dt, prev_cam_pos);

        task_scope.reset();
        task_scope.emplace("Skeletal animation", "Simulation");
        animate_skinned_meshes();

        task_scope.reset();
        task_scope.emplace("Cloth simulation and upload", "Simulation");
        simulate_cloth(dt);

        task_scope.reset();
        task_scope.emplace("Weather and lighting", "Simulation");
        prepare_frame_lighting(dt, was_running);

        task_scope.reset();
        task_scope.emplace("Rendering", "Rendering");
        const FrameResult frame_result = render_scene_frame(trace_context);
        trace_iteration.finish(frame_result.presented ? profile::FrameOutcome::Accepted
            : profile::FrameOutcome::Rejected,
            frame_result.presented ? ++microprofile_submission_id_ : 0);

        task_scope.reset();
        task_scope.emplace("Frame statistics and diagnostics", "Application");
        record_frame_statistics(frame_result, was_running, advance_capture, running);

        // Service the overlay's configuration edits/intents captured during
        // the draw callback BEFORE the benchmark intents, in the fixed order
        // edits → save → load → reload, and before the next render_frame call
        // (in-ui-configuration). This applies Live_Settings
        // to the running renderer, services save/load through the Config_File
        // module, and runs any Benchmark_Reload.
        applyConfigIntents();
        service_microprofiler();
        if (retired_reload_error_) break;

        apply_overlay_intents(running);

        if (!printed_tex_stats && stats_.frame_count() > 1) {
            printed_tex_stats = true;
            std::printf("  Textures: %d matched, %d unmatched\n",
                        materials_.hits(), materials_.misses());
            if (!materials_.missed_surfaces().empty()) {
                std::printf("  Unmatched surfaces:\n");
                for (const auto& s : materials_.missed_surfaces())
                    std::printf("    %s\n", s.c_str());
            }
        }

        service_microprofile_export(running);

        // Filament can reject submissions while retiring GPU work or
        // enforcing its skip policy.
        // Retry after a short scheduler wait rather than flooding its
        // command stream and the recorder with unchanged render attempts.
        // Accepted frames stay uncapped. Service input-derived intents and
        // exports above first; the next frame clock includes this wait and
        // fixed-step captures still advance only after an accepted frame.
        if (!frame_result.presented && running && !exit_requested_) {
            task_scope.reset();
            task_scope.emplace("Rejected submission retry", "Wait");
            // Scale retries to the last asynchronously completed GPU
            // duration: about sixteen checks per GPU frame, with an
            // eight-millisecond ceiling for responsive controls. No query
            // is waited on; unavailable timing uses a one-millisecond retry.
            std::this_thread::sleep_for(submission_retry_.delay());
        }

    }
}

} // namespace heaven
