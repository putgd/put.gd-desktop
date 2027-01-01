# The putgd-record helper and the tests built from its sources.
# Screen recording helper (#50): GStreamer acquisition and FFmpeg export live in
# this transient process only; the resident never links a media library.
option(PUTGD_RECORDING "Build the putgd-record screen recording helper when the GStreamer and FFmpeg development libraries are present" ON)
if(PUTGD_RECORDING AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
  pkg_check_modules(PUTGD_GST IMPORTED_TARGET gstreamer-1.0>=1.24 gstreamer-video-1.0>=1.24 gstreamer-app-1.0>=1.24)
  pkg_check_modules(PUTGD_AV IMPORTED_TARGET libavcodec>=60.31 libavformat>=60.16 libavfilter>=9.12 libavutil>=58.29 libswscale>=7.5 libswresample>=4.12)
  if(PUTGD_GST_FOUND AND PUTGD_AV_FOUND)
    # The helper and the storage test use the same session, including the
    # generated protocols, Qt resources and desktop-specific definitions.
    # Export and poster tests need only the media code, without acquisition.
    add_library(putgd_record_export STATIC
      src/record/Annotation.cpp src/record/ClipExporter.cpp src/record/FrameScaler.cpp src/record/HwDecode.cpp
      src/record/Poster.cpp src/record/DebugLog.cpp src/record/AvSync.cpp)
    target_link_libraries(putgd_record_export PUBLIC putgd_editor_model putgd_core PkgConfig::PUTGD_AV)

    # Overlays.cpp depends on layer shell in the helper. Keep it out of the
    # review widgets shared with the offscreen review and UI catalog.
    add_library(putgd_record_review STATIC
      src/record/ReviewWindow.cpp src/record/ReviewPanel.cpp src/record/FilmstripTimeline.cpp
      src/record/Filmstrip.cpp src/record/FrameTimes.cpp src/record/BarPlacement.cpp src/record/ScrollBar.cpp)
    target_link_libraries(putgd_record_review PUBLIC putgd_record_export putgd_host_open putgd_fonts putgd_file_dialog PRIVATE Qt6::DBus)

    set(PUTGD_GSTREAMER_PLUGIN_PATH "" CACHE STRING "GStreamer system plugin search path for the recording helper")
    if(PUTGD_GSTREAMER_PLUGIN_PATH)
      set_source_files_properties(src/record/BundledRuntime.cpp PROPERTIES COMPILE_DEFINITIONS
        "PUTGD_GSTREAMER_PLUGIN_PATH=\"${PUTGD_GSTREAMER_PLUGIN_PATH}\"")
    endif()
    add_library(putgd_x11_escape_watch STATIC src/record/X11EscapeWatch.cpp)
    target_link_libraries(putgd_x11_escape_watch PUBLIC Qt6::Core putgd_build_options PRIVATE putgd_strings PkgConfig::PUTGD_XCB PkgConfig::PUTGD_XCB_XINPUT)
    add_library(putgd_record_session OBJECT
      src/record/ClickCheck.cpp src/record/MediaProbe.cpp src/record/EncoderCheck.cpp
      src/record/BundledRuntime.cpp src/record/PortalScreenCast.cpp src/record/MutterScreenCast.cpp
      src/record/WaylandAcquisition.cpp src/record/PipeWireSource.cpp src/record/X11Targets.cpp src/record/AdaptiveRate.cpp
      src/record/RecordingPipeline.cpp src/record/PauseTimeline.cpp src/record/RecordSession.cpp src/record/ExportProcess.cpp
      src/record/Microphones.cpp src/record/ClickOverlay.cpp src/record/X11Clicks.cpp
      src/record/Overlays.cpp)
    # wlr-capture (#1275): ext-image-copy-capture frames into appsrc on compositors
    # with no screencast service (Budgie on labwc, Magpie).
    target_sources(putgd_record_session PRIVATE src/record/ImageCopySource.cpp)
    target_include_directories(putgd_record_session PUBLIC src "${protocol_dir}")
    target_link_libraries(putgd_record_session PUBLIC putgd_wayland_protocols putgd_wayland_virtual_pointer PkgConfig::PUTGD_XCB_XINPUT)
    # Scroll capture (#1376), the helper's second session kind: the same sources
    # into a frame tap and a stitcher, and one injector per desktop (XTest, Mutter
    # RemoteDesktop, KWin fake input, a wlroots virtual pointer).
    target_sources(putgd_record_session PRIVATE src/core/ScrollTracker.cpp src/core/ScrollSignature.cpp src/core/ScrollCanvas.cpp src/core/ScrollScores.cpp src/core/ScrollSearch.cpp src/core/ScrollChoice.cpp src/core/ScrollRedraw.cpp src/core/ScrollAlignment.cpp src/core/ScrollLists.cpp src/core/ScrollRepeats.cpp src/core/ScrollRecovery.cpp src/core/ScrollWarnings.cpp src/core/ScrollColourCheck.cpp src/core/ScrollWait.cpp src/core/ScrollVideoEdge.cpp src/core/ScrollDynamic.cpp src/core/ScrollLatePictures.cpp src/core/ScrollVeil.cpp src/core/ScrollLearning.cpp src/core/ScrollGround.cpp src/core/ScrollPinMask.cpp src/core/ScrollLoose.cpp src/core/ScrollPaneHistory.cpp src/core/ScrollPaneEdges.cpp src/core/ScrollPaneDraw.cpp src/core/UnevenLines.cpp src/core/SideStep.cpp src/core/MovingScreen.cpp src/record/ScrollSession.cpp src/record/ScrollSpool.cpp src/record/FrameTap.cpp
      src/record/ScrollCapture.cpp src/record/ScrollInjectors.cpp src/record/X11ScrollInjector.cpp)
    target_link_libraries(putgd_record_session PUBLIC PkgConfig::PUTGD_XCB_XTEST putgd_hyprland_ipc putgd_x11_capture putgd_x11_escape_watch)
    target_link_libraries(putgd_record_session PUBLIC putgd_record_review putgd_ui_control
      putgd_dialog_attachment putgd_x11_native_snapshot Qt6::DBus PkgConfig::PUTGD_GST PkgConfig::PUTGD_XCB)
    if(TARGET putgd_kde)
      # KWin's screencast protocol (vendored XML) for the dialog-free KDE path.
      set(kde_screencast_protocol "${CMAKE_CURRENT_SOURCE_DIR}/src/platform/kde/protocols/zkde-screencast-unstable-v1.xml")
      add_custom_command(OUTPUT "${protocol_dir}/zkde-screencast-unstable-v1-client-protocol.h"
        COMMAND "${PUTGD_WAYLAND_SCANNER}" client-header "${kde_screencast_protocol}" "${protocol_dir}/zkde-screencast-unstable-v1-client-protocol.h"
        DEPENDS "${kde_screencast_protocol}" VERBATIM)
      add_custom_command(OUTPUT "${protocol_dir}/zkde-screencast-unstable-v1-protocol.c"
        COMMAND "${PUTGD_WAYLAND_SCANNER}" private-code "${kde_screencast_protocol}" "${protocol_dir}/zkde-screencast-unstable-v1-protocol.c"
        DEPENDS "${kde_screencast_protocol}" VERBATIM)
      # KWin's fake input protocol (vendored XML, plasma-wayland-protocols): the scroll capture's wheel on Plasma.
      set(kde_fake_input_protocol "${CMAKE_CURRENT_SOURCE_DIR}/src/platform/kde/protocols/fake-input.xml")
      add_custom_command(OUTPUT "${protocol_dir}/fake-input-client-protocol.h"
        COMMAND "${PUTGD_WAYLAND_SCANNER}" client-header "${kde_fake_input_protocol}" "${protocol_dir}/fake-input-client-protocol.h"
        DEPENDS "${kde_fake_input_protocol}" VERBATIM)
      add_custom_command(OUTPUT "${protocol_dir}/fake-input-protocol.c"
        COMMAND "${PUTGD_WAYLAND_SCANNER}" private-code "${kde_fake_input_protocol}" "${protocol_dir}/fake-input-protocol.c"
        DEPENDS "${kde_fake_input_protocol}" VERBATIM)
      target_sources(putgd_record_session PRIVATE src/record/KdeFakeInput.cpp "${protocol_dir}/fake-input-client-protocol.h" "${protocol_dir}/fake-input-protocol.c")
      target_sources(putgd_record_session PRIVATE src/record/KdeScreencast.cpp
        "${protocol_dir}/zkde-screencast-unstable-v1-client-protocol.h" "${protocol_dir}/zkde-screencast-unstable-v1-protocol.c")
      target_compile_definitions(putgd_record_session PUBLIC PUTGD_RECORD_KDE_SCREENCAST=1)
      if(PUTGD_LAYER_SHELL_REGION)
        # The screenshot region selector and overlay layer surfaces for the
        # ready ring, dimming and control bar on Plasma Wayland.
        target_compile_definitions(putgd_record_session PUBLIC PUTGD_HAVE_LAYER_SHELL=1 PUTGD_RECORD_LAYER_SHELL=1)
        target_link_libraries(putgd_record_session PUBLIC putgd_wayland_overlay LayerShellQt::Interface)
      endif()
    endif()
    add_executable(putgd-record src/record/main.cpp)
    target_link_libraries(putgd-record PRIVATE putgd_record_session)
    install(TARGETS putgd-record RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
    if(BUILD_TESTING)
      # Exercise the production helper session, timer, media drain and review with
      # controlled storage samples on a private Xvfb display (not desktop proof).
      add_executable(test_recording_storage tests/integration/test_recording_storage.cpp)
      target_link_libraries(test_recording_storage PRIVATE putgd_record_session Qt6::Test)
      add_test(NAME recording_storage_integration COMMAND test_recording_storage)
      set_tests_properties(recording_storage_integration PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 90)
      # #3100: the pictures the recorder fetches itself start with the clip, and again for the next encoder.
      # The real pipeline with a stand-in for the compositor's pictures and for PipeWire's, so ImageCopySource.cpp and PipeWireSource.cpp stay out.
      add_executable(test_recording_image_copy_start tests/integration/test_recording_image_copy_start.cpp
        src/record/RecordingPipeline.cpp src/record/AdaptiveRate.cpp src/record/PauseTimeline.cpp
        src/record/Microphones.cpp src/record/ClickOverlay.cpp src/record/WaylandAcquisition.cpp)
      target_link_libraries(test_recording_image_copy_start PRIVATE putgd_record_export PkgConfig::PUTGD_GST Qt6::DBus Qt6::Test)
      add_test(NAME recording_image_copy_start_integration COMMAND test_recording_image_copy_start)
      set_tests_properties(recording_image_copy_start_integration PROPERTIES TIMEOUT 60)
      # #2922: a screen-cast buffer marked as empty never becomes a scrolling capture's frame.
      add_executable(test_frame_tap tests/unit/test_frame_tap.cpp)
      target_link_libraries(test_frame_tap PRIVATE putgd_record_session Qt6::Test)
      add_test(NAME frame_tap_contract COMMAND test_frame_tap)
      set_tests_properties(frame_tap_contract PROPERTIES TIMEOUT 60)
      # #4553: GNOME sends a scaled display's own pixels; the size the recording expects comes from Mutter's displays.
      add_executable(test_mutter_screencast tests/integration/test_mutter_screencast.cpp)
      target_include_directories(test_mutter_screencast PRIVATE tests)
      target_link_libraries(test_mutter_screencast PRIVATE putgd_record_session Qt6::DBus Qt6::Test)
      add_test(NAME mutter_screencast_integration COMMAND dbus-run-session --config-file=${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/dbus-session-isolated.conf -- $<TARGET_FILE:test_mutter_screencast>)
      set_tests_properties(mutter_screencast_integration PROPERTIES TIMEOUT 60)
      add_executable(test_media_probe tests/unit/test_media_probe.cpp)
      target_link_libraries(test_media_probe PRIVATE putgd_record_session Qt6::Test)
      add_test(NAME media_probe_contract COMMAND test_media_probe)
      set_tests_properties(media_probe_contract PROPERTIES TIMEOUT 60)
      # #86, #1635: exported masks and cut-audio exclusion privacy checks.
      add_executable(test_export_av_sync tests/unit/test_export_av_sync.cpp)
      target_link_libraries(test_export_av_sync PRIVATE putgd_record_export Qt6::Test)
      add_test(NAME export_av_sync_contract COMMAND test_export_av_sync)
      set_tests_properties(export_av_sync_contract PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
      # #4590: an export in a process of its own gives the same file, and its death takes nothing with it.
      add_executable(test_export_process tests/integration/test_export_process.cpp)
      target_link_libraries(test_export_process PRIVATE putgd_record_session Qt6::Test)
      target_compile_definitions(test_export_process PRIVATE PUTGD_RECORD_HELPER="$<TARGET_FILE:putgd-record>")
      add_dependencies(test_export_process putgd-record)
      add_test(NAME export_process_integration COMMAND test_export_process)
      set_tests_properties(export_process_integration PROPERTIES TIMEOUT 120 ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
      # #112: History's poster frame keeps an export's masks and refuses invalid/oversized inputs.
      add_executable(test_poster tests/unit/test_poster.cpp)
      target_link_libraries(test_poster PRIVATE putgd_record_export Qt6::Test)
      add_test(NAME poster_contract COMMAND test_poster)
      # #3683: preview, playback, filmstrip, skimmer and poster follow each frame's colorspace and range.
      add_executable(test_frame_colorspace tests/unit/test_frame_colorspace.cpp src/record/Filmstrip.cpp)
      target_link_libraries(test_frame_colorspace PRIVATE putgd_record_export Qt6::Test)
      add_test(NAME frame_colorspace_contract COMMAND test_frame_colorspace)
      set_tests_properties(frame_colorspace_contract PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
      # #283: discarding a recording only after its confirmation, upload waiting for edits, and cover masks.
      # The catalog and offscreen review use the same overlays without layer shell.
      add_library(test_review_window_support OBJECT src/record/Overlays.cpp)
      target_link_libraries(test_review_window_support PUBLIC putgd_record_review putgd_region_overlay putgd_x11_escape_watch PkgConfig::PUTGD_XCB PkgConfig::PUTGD_XCB_XINPUT)
      add_executable(test_review_window_actions tests/gui/test_review_window_actions.cpp)
      target_link_libraries(test_review_window_actions PRIVATE test_review_window_support Qt6::Test)
      add_test(NAME gui_review_window_actions COMMAND test_review_window_actions)
      set_tests_properties(gui_review_window_actions PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen:configfile=${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/offscreen-one-monitor.json" TIMEOUT 60)
      # #4609: a logout on Plasma closes the review without its question; a stand-in owns Plasma's logout service.
      add_executable(test_review_logout tests/gui/test_review_logout.cpp)
      target_link_libraries(test_review_logout PRIVATE test_review_window_support Qt6::DBus Qt6::Test)
      add_test(NAME gui_review_logout COMMAND dbus-run-session --config-file=${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/dbus-session-isolated.conf -- $<TARGET_FILE:test_review_logout>)
      set_tests_properties(gui_review_logout PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 60)
    endif()
  else()
    message(STATUS "putgd-record not built: GStreamer >= 1.24 and FFmpeg >= 6.1 development libraries are required; screen recording reports recording_helper_missing")
  endif()
endif()
