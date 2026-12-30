# Keep AUTOMOC on by default, especially for tests. These targets have no
# meta-object declarations in their sources or matching headers. Remove a
# target here when adding its first Q_OBJECT, Q_GADGET or Q_NAMESPACE.
foreach(target IN ITEMS
    putgd putgd-ui putgd-cli putgd-capture putgd-region putgd-record putgd-ocr
    putgd-clipboard-keeper putgd-sftp-askpass putgd-session-lock-fixture
    putgd_crash putgd_text_protocol putgd_text_child putgd_capture_style
    putgd_capture_style_render putgd_host_environment putgd_credentials
    putgd_session_lock putgd_x11_native_snapshot putgd_capture_cursor
    putgd_keyboard_map putgd_minimized_window putgd_session_protocol
    putgd_ui_state putgd_about putgd_shortcut_keyboard putgd_open_link
    putgd_fonts putgd_quick_backend putgd_dialog_attachment putgd_preview_reader
    putgd_quick_redact putgd_minisign putgd_encrypt_page putgd_encrypt
    putgd_ocr_logic putgd_ocr_emoji_data putgd_ocr_engine
    putgd_provider_exchange putgd_worker_stdio putgd_oauth_loopback putgd_worker_http
    putgd_s3_runtime putgd_s3_wire putgd_s3 putgd_s3_module putgd_s3_worker_host putgd-s3-worker
    putgd_b2 putgd-b2-worker putgd_proton
    putgd_http_rules putgd_http putgd-http-worker
    putgd_dav_rules putgd_dav putgd-webdav-worker
    putgd_sftp_rules putgd_sftp_wire putgd_sftp putgd-sftp-worker
    putgd_gcs_rules putgd_gcs_crypto putgd_gcs putgd-gcs-worker
    putgd_gdrive_rules putgd_gdrive putgd-gdrive-worker
    putgd_dropbox_rules putgd_dropbox putgd-dropbox-worker
    putgd_uguu_rules putgd_uguu putgd-uguu-worker
    putgd_catbox_rules putgd_catbox putgd-catbox-worker
    putgd_imgur_rules putgd_imgur putgd-imgur-worker)
  if(TARGET ${target})
    set_target_properties(${target} PROPERTIES AUTOMOC OFF)
  endif()
endforeach()
