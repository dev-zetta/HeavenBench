/*
 * HeavenBench — Visual capture, profile sampling and render metadata
 *
 * Part of the Application implementation; see app/application.h.
 */
#include "app/application.h"

namespace heaven {

// These controls are startup actions, separate from saved preferences and
// benchmark scoring. The sidecar records the actual camera and drawable.
void Application::initialize_capture_camera() {
    if (!config_.render_test_scene.empty()) {
        const auto scenes = render_test_scene_catalog();
        const auto it = std::ranges::find_if(scenes, [this](const auto& s) {
            return s.id == config_.render_test_scene;
        });
        if (it == scenes.end()) throw std::runtime_error("Unknown render test scene");
        const auto& pose = it->camera_pose;
        camera_.position = {pose[0], pose[1], pose[2]};
        camera_.yaw = pose[3];
        camera_.pitch = pose[4];
        camera_.fov = it->fov;
        camera_collision_.set_enabled(false);
    } else camera_.fov = capture_.fov;
    if (capture_.tour_time) {
        if (camera_path_.keyframes.empty() || *capture_.tour_time > camera_path_.duration) {
            throw std::runtime_error("Camera tour time is outside the loaded path");
        }
        camera_path_.apply_clamped(*capture_.tour_time, camera_);
        config_.time_of_day = camera_path_.time_of_day_clamped(
            *capture_.tour_time, config_.time_of_day);
    } else if (capture_.camera_pose) {
        const auto& pose = *capture_.camera_pose;
        camera_.position = {pose[0], pose[1], pose[2]};
        camera_.yaw = pose[3];
        camera_.pitch = pose[4];
        camera_.fov = capture_.fov;
    }
    if (capture_.fov_explicit) camera_.fov = capture_.fov;
    if (capture_.output) {
        const auto parent = std::filesystem::path(*capture_.output).parent_path();
        if (!parent.empty()) std::filesystem::create_directories(parent);
        camera_collision_.set_enabled(false);
    }
    if (capture_.profile_output) {
        const auto parent = std::filesystem::path(*capture_.profile_output).parent_path();
        if (!parent.empty()) std::filesystem::create_directories(parent);
        camera_collision_.set_enabled(false);
    }
}

std::string Application::capture_path() const {
    if (!capture_.output) throw std::logic_error("Cannot finish capture without an output path");
    if (capture_index_ == 0) return *capture_.output;
    const std::filesystem::path path(*capture_.output);
    return (path.parent_path() / std::format("{}.{:06d}{}",
        path.stem().string(), capture_index_, path.extension().string())).string();
}

void Application::finish_capture() {
    const auto image_path = capture_path();
    const std::string config_path = image_path + ".config.json";
    const auto errors = write_config_file(config_path, config_);
    if (!errors.empty()) throw std::runtime_error(errors.front());
    nlohmann::json metadata{
        {"schema", 1}, {"image", image_path}, {"config", config_path},
        {"render_test_scene", config_.render_test_scene},
        {"sequence_index", capture_index_}, {"sequence_count", capture_.count},
        {"width", window_.width}, {"height", window_.height},
        {"camera_position", {camera_.position.x, camera_.position.y, camera_.position.z}},
        {"camera_yaw", camera_.yaw}, {"camera_pitch", camera_.pitch}, {"camera_fov", camera_.fov},
        {"tour_time", capture_.tour_time ? nlohmann::json(capture_tour_time()) : nlohmann::json(nullptr)},
        {"tour_start_time", capture_.tour_time ? nlohmann::json(*capture_.tour_time) : nlohmann::json(nullptr)},
        {"tour_duration", capture_.tour_time ? nlohmann::json(camera_path_.duration) : nlohmann::json(nullptr)},
        {"tour_motion", capture_.tour_motion},
        {"time_of_day", config_.time_of_day}, {"simulation_time", render_time_},
        {"presented_frames", capture_presented_frames_},
        {"fixed_step", capture_.realtime ? nlohmann::json(nullptr) : nlohmann::json(1.0 / capture_.fps)},
        {"realtime", capture_.realtime},
        {"floating_islands_frozen", !capture_.floating_motion},
        {"overlay_visible", overlay_ui_.microprofiler_open()},
        {"render_api", backend_->render_api_name()}, {"gpu", active_gpu_name_},
        {"driver", active_gpu_info_.driver_name}, {"driver_version", active_gpu_info_.driver_version},
        {"format", config_.hdr ? "P6 diagnostic HDR preview: PQ decoded to nits, Rec.2020 to sRGB, divided by paper white, per-channel Reinhard, sRGB OETF" : "P6 RGB8 SDR, top row first"}, {"benchmark_score", false}
    };
    if (capture_.camera_to && capture_.camera_pose && capture_camera_sample_) {
        const auto& sample = *capture_camera_sample_;
        metadata["camera_position"] = {sample.pose[0], sample.pose[1], sample.pose[2]};
        metadata["camera_yaw"] = sample.pose[3];
        metadata["camera_pitch"] = sample.pose[4];
        metadata["camera_fov"] = capture_.fov;
        metadata["capture_camera_motion"] = {
            {"schema", 1}, {"start_pose", *capture_.camera_pose},
            {"end_pose", *capture_.camera_to}, {"current_pose", sample.pose},
            {"interpolation", "linear world position and pitch; shortest-arc yaw; exact endpoints"},
            {"clock", "accepted application capture submissions; rejected attempts retain the same pose"},
            {"source_index", sample.source_index}, {"total_sources", sample.total_sources},
            {"fraction", sample.fraction}, {"vertical_fov", capture_.fov}
        };
    }
    if (config_.hdr) {
        auto raw_path = std::filesystem::path(image_path);
        raw_path.replace_extension(".pq.pfm");
        metadata["hdr_pq_image"] = raw_path.string();
        metadata["hdr_pq_format"] = "PFM float32 PQ Rec.2020 RGB, bottom-up rows, before swapchain quantization; not physical display calibration";
    }
    append_render_metadata(metadata);
    if (scene_markers_) metadata["scene_start_times"] = scene_markers_->times;
    metadata["scene_objects"] = nlohmann::json::array();
    for (const auto& instance : scene_.instances) {
        if (instance.mesh_index < 0 ||
            !std::cmp_less(instance.mesh_index, scene_.gpu_meshes.size())) continue;
        const auto& mesh = scene_.gpu_meshes[instance.mesh_index];
        const auto center = glm::vec3(instance.transform *
            glm::vec4((mesh.bbox_min + mesh.bbox_max) * 0.5f, 1.0f));
        metadata["scene_objects"].push_back({{"mesh", mesh.path},
            {"center", {center.x, center.y, center.z}}});
    }
    metadata["particle_emitters"] = nlohmann::json::array();
    for (const auto& emitter : scene_.particle_emitters) {
        const auto position = glm::vec3(emitter.transform[3]);
        metadata["particle_emitters"].push_back({{"name", emitter.name},
            {"material", emitter.material_name},
            {"position", {position.x, position.y, position.z}}});
    }
    std::ofstream output(image_path + ".json");
    output << metadata.dump(2) << '\n';
    output.close();
    if (!output) throw std::runtime_error("Cannot write capture metadata");
    ++capture_index_;
    capture_finished_ = capture_index_ == capture_.count;
    capture_requested_ = false;
    std::printf("Capture complete: %s (%d presented frames)\n",
                image_path.c_str(), capture_presented_frames_);
}

void Application::append_render_metadata(nlohmann::json& metadata) {
    metadata["hardware_telemetry"] = hardware_telemetry_metadata();
    const bool authored_test = render_test_scene_uses_assets(config_.render_test_scene);
    if (!config_.render_test_scene.empty()) {
        metadata["render_test_source_kind"] = authored_test ? "authored-assets" : "procedural";
    }
    if (render_test_) {
        metadata["render_test_inputs"] = {
            {"objects", scene_.instances.size()}, {"meshes", scene_.gpu_meshes.size()},
            {"material_records", render_test_->materials.size()},
            {"grounds", render_test_->grounds.size()},
            {"animated_objects", scene_.animated.size()}, {"cloth_bodies", scene_.cloths.size()},
            {"lights", scene_.lights.size()}, {"emitters", scene_.particle_emitters.size()}
        };
    } else if (authored_test) {
        // Resolving every surface is expensive and only changes with the
        // loaded scene, so cache it (reset by rebuildFromActiveConfig).
        if (!authored_material_bindings_) {
            auto bindings = nlohmann::json::array();
            for (const auto& mesh : scene_.gpu_meshes) {
                for (const auto& surface : mesh.surfaces) {
                    if (!surface.handle || !surface.index_count) continue;
                    const auto material = resolve_scene_material(mesh.path, surface.name, config_);
                    if (material.hidden) continue;
                    bindings.push_back({{"mesh", mesh.path}, {"surface", surface.name},
                        {"material", material.material_name}, {"parent_chain", material.parent_chain}});
                }
            }
            authored_material_bindings_ = std::move(bindings);
        }
        const auto& bindings = *authored_material_bindings_;
        metadata["render_test_inputs"] = {
            {"objects", scene_.instances.size()}, {"meshes", scene_.gpu_meshes.size()},
            {"material_records", bindings.size()}, {"grounds", 0},
            {"animated_objects", scene_.animated.size()}, {"cloth_bodies", scene_.cloths.size()},
            {"lights", scene_.lights.size()}, {"emitters", scene_.particle_emitters.size()}
        };
        metadata["render_test_material_bindings"] = bindings;
        metadata["render_test_asset_sources"] = scene_.source_node_files;
    }
    const auto render_scale = backend_->render_resolution_scale();
    metadata["render_resolution_scale"] = {render_scale.x, render_scale.y};
    const auto shading_rate = backend_->variable_rate_shading_status();
    metadata["variable_rate_shading"] = {
        {"requested", variable_rate_shading_mode_id(shading_rate.requested)},
        {"effective", variable_rate_shading_mode_id(shading_rate.effective)},
        {"supported_2x1", shading_rate.supported_2x1},
        {"supported_2x2", shading_rate.supported_2x2},
        {"reason", shading_rate.reason},
        {"scope", "Eligible opaque lit main-color draws; masked, transparent, unlit, depth, shadows, SSR, post-processing and UI stay full-rate"},
        {"execution_evidence", "Effective request and native draw counts do not measure fragment invocations or display FPS"}
    };
    metadata["fixture_dynamic_resolution_fixed"] =
        !config_.render_test_scene.empty() && config_.features.dynamic_resolution;
    const auto features = backend_->renderer_feature_stats();
    metadata["renderer_features"] = {
        {"enabled", features.enabled_render_features}, {"total", features.total_render_features},
        {"msaa_samples", features.msaa_samples}, {"refraction_active", features.refraction_active},
        {"msaa_requested", features.msaa_requested}, {"msaa_active", features.msaa_active},
        {"custom_msaa_resolve", features.custom_msaa_resolve},
        {"alpha_to_coverage", features.alpha_to_coverage},
        {"gpu_instancing", features.gpu_instancing}, {"gpu_skinning", features.gpu_skinning},
        {"ibl_prefiltered", features.ibl_prefiltered},
        {"hires_textures", features.hires_textures}, {"original_textures", features.original_textures},
        {"srgb_textures", features.srgb_textures},
        {"legacy_color_textures", features.legacy_color_textures},
        {"scalar_textures", features.scalar_textures},
        {"normal_textures", features.normal_textures},
        {"hdr_textures", features.hdr_textures},
        {"texture_fallbacks", features.texture_fallbacks},
        {"experimental_workflow_surfaces", features.experimental_workflow_surfaces},
        {"color_grading", config_.features.color_grading},
        {"physical_camera", config_.features.physical_camera},
        {"bloom_enabled", features.bloom_enabled},
        {"bloom_strength", features.bloom_strength},
        {"dynamic_resolution", config_.features.dynamic_resolution}
    };
    // CLI-only controls are deliberately absent from saved preferences.
    // Retain them here so an audit can prove the effective render inputs.
    const auto vec3 = [](const glm::vec3& v) {
        return nlohmann::json::array({v.x, v.y, v.z});
    };
    const auto vec4 = [](const glm::vec4& v) {
        return nlohmann::json::array({v.x, v.y, v.z, v.w});
    };
    metadata["runtime_settings"] = {
        {"bloom_strength_requested", tonemap_.bloom_strength},
        {"tone_mapper", to_string(config_.tone_mapper)},
        {"output_tone_mapper", config_.hdr ? "GT7" : to_string(config_.tone_mapper)},
        {"specular_aa_quality", static_cast<int>(config_.quality.specular_aa_level)},
        {"dynamic_resolution_min_scale", config_.quality.dynres_min_scale},
        {"aperture", config_.physical_camera.aperture},
        {"shutter", config_.physical_camera.shutter_speed},
        {"iso", config_.physical_camera.sensitivity},
        {"grading_temperature", config_.grading.temperature},
        {"grading_tint", config_.grading.tint},
        {"grading_contrast", config_.grading.contrast},
        {"grading_saturation", config_.grading.saturation},
        {"grading_night_adaptation", config_.grading.night_adaptation},
        {"grading_mixer_red", vec3(config_.grading.mixer_red)},
        {"grading_mixer_green", vec3(config_.grading.mixer_green)},
        {"grading_mixer_blue", vec3(config_.grading.mixer_blue)},
        {"grading_shadows", vec4(config_.grading.shadows)},
        {"grading_midtones", vec4(config_.grading.midtones)},
        {"grading_highlights", vec4(config_.grading.highlights)},
        {"grading_slope", vec3(config_.grading.cdl_slope)},
        {"grading_offset", vec3(config_.grading.cdl_offset)},
        {"grading_power", vec3(config_.grading.cdl_power)}
    };
}

float Application::capture_tour_time() const {
    return std::min(capture_.tour_time.value_or(0.0f) +
        (capture_.tour_motion ? static_cast<float>(render_time_) : 0.0f), camera_path_.duration);
}

bool Application::record_profile_frame(const std::string& path, float interval, const FrameTimings& timings) {
    profile_elapsed_ += static_cast<double>(interval);
    profile_intervals_.push_back(interval);
    profile_samples_.push_back({interval, timings.camera_ms, timings.scene_sync_ms,
        timings.feature_ms, timings.render_submit_ms, timings.gpu_ms});
    if (profile_elapsed_ < capture_.profile_seconds) return false;
    const auto window = measure_perf_window(profile_intervals_);
    if (!window.valid) throw std::runtime_error("Profile has no complete 60-second measurement window");
    const auto errors = write_config_file(path + ".config.json", config_);
    if (!errors.empty()) throw std::runtime_error(errors.front());
    auto samples_json = nlohmann::json::array();
    samples_json.get_ref<nlohmann::json::array_t&>().reserve(profile_samples_.size());
    for (const auto& s : profile_samples_) {
        samples_json.push_back({s.interval, s.camera_ms, s.scene_sync_ms,
            s.feature_ms, s.render_submit_ms, s.gpu_ms});
    }
    nlohmann::json report{
        {"schema", 1}, {"benchmark_score", false}, {"screenshot_readback", false},
        {"overlay_visible", overlay_ui_.microprofiler_open()}, {"floating_islands_frozen", false},
        {"api", backend_->render_api_name()}, {"gpu", active_gpu_name_},
        {"driver", active_gpu_info_.driver_name}, {"driver_version", active_gpu_info_.driver_version},
        {"width", window_.width}, {"height", window_.height},
        {"camera_position", {camera_.position.x, camera_.position.y, camera_.position.z}},
        {"camera_yaw", camera_.yaw}, {"camera_pitch", camera_.pitch}, {"camera_fov", camera_.fov},
        {"warmup_seconds", window.warmup_seconds}, {"measured_seconds", window.window_seconds},
        {"measured_frames", window.frames_in_window}, {"average_fps", window.mean_fps},
        {"columns", {"presented_interval_seconds", "camera_ms", "scene_sync_ms", "features_ms",
                     "render_submit_ms", "last_completed_gpu_ms"}},
        {"gpu_timing_note", "Asynchronous last-completed whole-frame samples; may lag or repeat, not per-pass timings"},
        {"samples_including_warmup", std::move(samples_json)}};
    append_render_metadata(report);
    report["hardware_telemetry_samples"] = profile_hardware_samples_;
    report["hardware_telemetry_samples_dropped"] = profile_hardware_samples_dropped_;
    std::ofstream output(path);
    output << report.dump(2) << '\n';
    output.close();
    if (!output) throw std::runtime_error("Cannot write frame profile");
    profile_finished_ = true;
    std::printf("Profile complete: %.2f FPS over %.2f seconds after %.2f-second warmup: %s\n",
        window.mean_fps, window.window_seconds, window.warmup_seconds, path.c_str());
    return true;
}

} // namespace heaven
