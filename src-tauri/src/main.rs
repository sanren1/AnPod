#![cfg_attr(all(windows, not(test)), windows_subsystem = "windows")]

#[allow(dead_code)]
mod aoa;
#[allow(dead_code)]
mod aoa_owner;
#[allow(dead_code)]
mod aoa_winusb;
mod applog;
mod audio;
mod hdc;
mod hdc_bootstrap;
mod receiver;
mod startup;
mod state;
// Receiver-side protocol, session, and handshake code below is a cross-language
// test oracle for the Java Receiver: the shipped binary only drives the host
// side, so clippy sees those items as dead. Keep the allowance until W6-4 moves
// the oracle into a #[cfg(test)] module. network_interface has no test-only
// items and stays under the gate.
#[allow(dead_code)]
mod discovery;
#[allow(dead_code)]
mod network;
mod network_interface;
#[allow(dead_code)]
mod p5c;
mod pc_update;
mod presence;
#[allow(dead_code)]
mod protocol;
#[allow(dead_code)]
mod security;
mod timing;

use pc_update::PcUpdater;
use state::{AoaDeviceTarget, AppSnapshot, AppState, OperationResult, UsbDirectConfiguration};
use tauri::{AppHandle, Emitter, Manager, State};

/// Logs a failed connection or mode command with a stable event name; the
/// error text is the user-facing message (IPv4 is masked by the logger).
fn log_command_error<T>(command: &str, result: Result<T, String>) -> Result<T, String> {
    if let Err(error) = &result {
        let event = if error.contains(receiver::RECEIVER_UPDATE_REQUIRED) {
            "receiver.update_required"
        } else {
            "command.failed"
        };
        applog::warn(
            "command",
            event,
            format_args!("command={command} error={error}"),
        );
    }
    result
}

#[tauri::command]
fn get_snapshot(state: State<'_, AppState>) -> AppSnapshot {
    state.snapshot()
}

#[tauri::command]
async fn refresh_devices(
    app: tauri::AppHandle,
    state: State<'_, AppState>,
) -> Result<AppSnapshot, String> {
    let snapshot = state.refresh_devices_from_ui().await?;
    let _ = app.emit("anpod://snapshot", &snapshot);
    Ok(snapshot)
}

#[tauri::command]
async fn list_aoa_targets(state: State<'_, AppState>) -> Result<Vec<AoaDeviceTarget>, String> {
    state.list_aoa_targets().await
}

#[tauri::command]
async fn list_aoa_switch_targets(
    state: State<'_, AppState>,
) -> Result<Vec<AoaDeviceTarget>, String> {
    state.list_aoa_switch_targets().await
}

#[tauri::command]
async fn switch_aoa_mode(
    app: tauri::AppHandle,
    state: State<'_, AppState>,
    target_id: String,
    release_adb_server: bool,
) -> Result<state::AoaSwitchResult, String> {
    log_command_error(
        "switch_aoa_mode",
        state
            .switch_aoa_mode(&app, &target_id, release_adb_server)
            .await,
    )
}

#[tauri::command]
async fn start_aoa_audio(
    app: tauri::AppHandle,
    state: State<'_, AppState>,
    target_id: String,
    binding_reference: String,
) -> Result<AppSnapshot, String> {
    log_command_error(
        "start_aoa_audio",
        state
            .start_aoa_audio(&app, &target_id, &binding_reference)
            .await,
    )
}

#[tauri::command]
async fn reconnect_last(
    app: tauri::AppHandle,
    state: State<'_, AppState>,
) -> Result<state::Preflight, String> {
    log_command_error("reconnect_last", state.reconnect_last(&app).await)
}

#[tauri::command]
async fn connect_device(
    app: tauri::AppHandle,
    state: State<'_, AppState>,
    serial: String,
) -> Result<OperationResult, String> {
    log_command_error("connect_device", state.connect_device(&app, serial).await)
}

#[tauri::command]
async fn connect_device_only(
    app: tauri::AppHandle,
    state: State<'_, AppState>,
    serial: String,
) -> Result<OperationResult, String> {
    log_command_error(
        "connect_device_only",
        state.connect_device_only(&app, serial).await,
    )
}

#[tauri::command]
async fn switch_device(
    app: tauri::AppHandle,
    state: State<'_, AppState>,
    serial: String,
) -> Result<OperationResult, String> {
    log_command_error("switch_device", state.switch_device(&app, serial).await)
}

#[tauri::command]
async fn disconnect(
    app: tauri::AppHandle,
    state: State<'_, AppState>,
) -> Result<OperationResult, String> {
    state.disconnect(&app).await
}

#[tauri::command]
fn select_device(state: State<'_, AppState>, serial: String) -> Result<AppSnapshot, String> {
    state.select_device(&serial)
}

#[tauri::command]
async fn set_output(
    app: tauri::AppHandle,
    state: State<'_, AppState>,
    output: String,
) -> Result<AppSnapshot, String> {
    log_command_error("set_output", state.set_output(&app, &output).await)
}

#[tauri::command]
async fn cancel_operation(
    app: tauri::AppHandle,
    state: State<'_, AppState>,
) -> Result<AppSnapshot, String> {
    Ok(state.cancel_operation(&app).await)
}

#[tauri::command]
fn update_setting(
    state: State<'_, AppState>,
    key: String,
    value: serde_json::Value,
) -> Result<AppSnapshot, String> {
    if key == "launchAtLogin" {
        let previous = state.snapshot().settings.launch_at_login;
        let enabled = value.as_bool().ok_or("无效设置值")?;
        startup::apply_launch_at_login(
            || startup::set_launch_at_login(enabled),
            || state.update_setting(&key, value),
            || startup::set_launch_at_login(previous),
        )?;
        return Ok(state.snapshot());
    }
    state.update_setting(&key, value)?;
    Ok(state.snapshot())
}

#[tauri::command]
async fn receiver_status(
    state: State<'_, AppState>,
    serial: String,
) -> Result<receiver::ReceiverStatus, String> {
    state.receiver_status(&serial).await
}

#[tauri::command]
fn answer_harmony_pairing(state: State<'_, AppState>, accept: bool) -> Result<AppSnapshot, String> {
    state.answer_harmony_pairing(accept)
}

#[tauri::command]
fn receiver_binding_profiles(
    state: State<'_, AppState>,
) -> Result<std::collections::BTreeMap<String, state::BindingProfile>, String> {
    state.receiver_binding_profiles()
}

#[tauri::command]
async fn preflight_connection(
    state: State<'_, AppState>,
    target: state::ConnectionTarget,
) -> Result<state::Preflight, String> {
    state.preflight_connection(&target).await
}

#[tauri::command]
async fn receiver_installed_version(
    state: State<'_, AppState>,
    serial: String,
) -> Result<Option<u32>, String> {
    state.receiver_installed_version(&serial).await
}

#[tauri::command]
async fn pair_usb_receiver(state: State<'_, AppState>, serial: String) -> Result<String, String> {
    log_command_error("pair_usb_receiver", state.pair_usb_receiver(&serial).await)
}

#[tauri::command]
async fn receiver_install(
    app: tauri::AppHandle,
    state: State<'_, AppState>,
    serial: String,
    operation_id: String,
) -> Result<receiver::ReceiverStatus, String> {
    state.receiver_install(&app, &serial, &operation_id).await
}

#[tauri::command]
async fn receiver_upgrade_usb(
    app: tauri::AppHandle,
    state: State<'_, AppState>,
    serial: String,
    binding_reference: String,
    operation_id: String,
) -> Result<receiver::ReceiverStatus, String> {
    state
        .receiver_upgrade_usb(&app, &serial, &binding_reference, &operation_id)
        .await
}

#[tauri::command]
async fn receiver_start(
    state: State<'_, AppState>,
    serial: String,
) -> Result<receiver::ReceiverStatus, String> {
    state.receiver_start(&serial).await
}

#[tauri::command]
async fn receiver_health(
    state: State<'_, AppState>,
    serial: String,
) -> Result<receiver::ReceiverStatus, String> {
    state.receiver_health(&serial).await
}

#[tauri::command]
async fn receiver_stop(
    state: State<'_, AppState>,
    serial: String,
) -> Result<receiver::ReceiverStatus, String> {
    state.receiver_stop(&serial).await
}

#[tauri::command]
async fn receiver_update_candidate(
    state: State<'_, AppState>,
) -> Result<Option<state::ReceiverUpdateCandidate>, String> {
    state.receiver_update_candidate().await
}

#[tauri::command]
async fn network_interfaces(
    _state: State<'_, AppState>,
) -> Result<Vec<network_interface::Ipv4Interface>, String> {
    tokio::task::spawn_blocking(network_interface::enumerate_private_ipv4)
        .await
        .map_err(|error| format!("读取网络接口失败：{error}"))?
}

#[tauri::command]
async fn receiver_network_interfaces(
    state: State<'_, AppState>,
    serial: String,
) -> Result<Vec<receiver::ReceiverInterface>, String> {
    state.receiver_network_interfaces(&serial).await
}

#[tauri::command]
fn receiver_binding_references(
    state: State<'_, AppState>,
    usb_direct: Option<bool>,
) -> Result<Vec<String>, String> {
    state.receiver_binding_choices(usb_direct.unwrap_or(false))
}

#[tauri::command]
async fn forget_harmony_binding(
    app: AppHandle,
    state: State<'_, AppState>,
    reference: String,
) -> Result<(), String> {
    let result = state.forget_harmony_binding(&reference).await;
    state.emit(&app);
    result
}

#[tauri::command]
async fn receiver_binding_reset_preview(
    state: State<'_, AppState>,
    serial: String,
) -> Result<receiver::BindingResetPreview, String> {
    state.receiver_binding_reset_preview(&serial).await
}

#[tauri::command]
async fn receiver_reset_binding(
    app: AppHandle,
    state: State<'_, AppState>,
    preview: receiver::BindingResetPreview,
) -> Result<receiver::BindingResetResult, String> {
    let result = state.receiver_reset_binding(preview).await;
    state.emit(&app);
    result
}

#[tauri::command]
async fn discover_network_receivers(
    state: State<'_, AppState>,
    local_address: String,
) -> Result<Vec<discovery::Candidate>, String> {
    state.discover_network_receivers(&local_address).await
}

#[tauri::command]
#[allow(clippy::too_many_arguments)]
async fn start_network_audio(
    app: tauri::AppHandle,
    state: State<'_, AppState>,
    local_address: String,
    peer: String,
    bootstrap_serial: Option<String>,
    receiver_address: Option<String>,
    receiver_prefix_length: Option<u8>,
    binding_reference: Option<String>,
    background_authorization_required: Option<bool>,
) -> Result<AppSnapshot, String> {
    log_command_error(
        "start_network_audio",
        state
            .start_network_audio(
                &app,
                &local_address,
                &peer,
                bootstrap_serial.as_deref(),
                receiver_address.as_deref(),
                receiver_prefix_length,
                binding_reference.as_deref(),
                background_authorization_required.unwrap_or(false),
            )
            .await,
    )
}

#[tauri::command]
async fn query_background_trust(
    state: State<'_, AppState>,
    target: state::BackgroundTrustTarget,
) -> Result<state::BackgroundTrustStatus, String> {
    state.query_background_trust(target).await
}

#[tauri::command]
async fn revoke_background_trust(
    app: tauri::AppHandle,
    state: State<'_, AppState>,
    target: state::BackgroundTrustTarget,
) -> Result<state::BackgroundTrustStatus, String> {
    state.revoke_background_trust(&app, target).await
}

#[tauri::command]
fn set_wireless_connection_offers(
    app: AppHandle,
    state: State<'_, AppState>,
    local_address: String,
    allowed: bool,
    binding_reference: Option<String>,
) -> Result<discovery::HostDiscoverySnapshot, String> {
    state.set_wireless_connection_offers(
        &local_address,
        allowed,
        binding_reference.as_deref(),
        move || {
            let _ = app.emit("anpod://offers-changed", ());
        },
    )
}

#[tauri::command]
async fn accept_wireless_connection_offer(
    app: tauri::AppHandle,
    state: State<'_, AppState>,
    offer_id: String,
    binding_reference: String,
) -> Result<AppSnapshot, String> {
    log_command_error(
        "accept_wireless_connection_offer",
        state
            .accept_wireless_connection_offer(&app, &offer_id, &binding_reference)
            .await,
    )
}

#[tauri::command]
async fn reconfigure_session(
    app: tauri::AppHandle,
    state: State<'_, AppState>,
    kind: String,
    value: String,
) -> Result<AppSnapshot, String> {
    log_command_error(
        "reconfigure_session",
        state.reconfigure_session(&app, &kind, &value).await,
    )
}

#[tauri::command]
async fn apply_audio_settings(
    app: AppHandle,
    state: State<'_, AppState>,
    audio_quality: String,
    playback_mode: String,
    binding_reference: Option<String>,
) -> Result<AppSnapshot, String> {
    log_command_error(
        "apply_audio_settings",
        state
            .apply_audio_settings(
                &app,
                &audio_quality,
                &playback_mode,
                binding_reference.as_deref(),
            )
            .await,
    )
}

#[tauri::command]
async fn begin_usb_direct_configuration(
    state: State<'_, AppState>,
    disconnect_current: bool,
) -> Result<UsbDirectConfiguration, String> {
    state
        .begin_usb_direct_configuration(disconnect_current)
        .await
}

#[tauri::command]
fn end_usb_direct_configuration(state: State<'_, AppState>, configuration_id: u64) -> AppSnapshot {
    state.end_usb_direct_configuration(configuration_id)
}

#[tauri::command]
fn show_main_window(window: tauri::WebviewWindow) -> Result<(), String> {
    window.show().map_err(|error| error.to_string())?;
    window.set_focus().map_err(|error| error.to_string())
}

#[tauri::command]
fn open_logs(state: State<'_, AppState>) -> Result<(), String> {
    state.open_logs()
}

#[tauri::command]
async fn export_diagnostics(state: State<'_, AppState>) -> Result<String, String> {
    state.export_diagnostics().await
}

#[tauri::command]
async fn check_pc_update(updater: State<'_, PcUpdater>) -> Result<pc_update::UpdateCheck, String> {
    updater.check().await
}

#[tauri::command]
async fn download_pc_update(
    updater: State<'_, PcUpdater>,
) -> Result<pc_update::PreparedUpdate, String> {
    updater.download().await
}

#[tauri::command]
async fn install_pc_update(
    app: AppHandle,
    state: State<'_, AppState>,
    updater: State<'_, PcUpdater>,
) -> Result<(), String> {
    let _install_guard = updater.reserve_install().await;
    let snapshot = state.snapshot();
    if snapshot.busy || snapshot.can_disconnect {
        return Err("请先手动断开当前连接，再安装更新。".into());
    }
    updater.ensure_prepared()?;
    let disconnected = state.disconnect(&app).await?;
    if !disconnected.success {
        return Err(disconnected.message);
    }
    let snapshot = state.snapshot();
    if snapshot.busy || snapshot.can_disconnect {
        return Err("断开后仍检测到活动会话或操作；为避免更新时写入文件，安装已取消。".into());
    }
    updater.install_reserved(&app).await
}

#[tauri::command]
fn get_pc_update_status(
    updater: State<'_, PcUpdater>,
) -> Result<pc_update::PcUpdateStatus, String> {
    updater.status()
}

#[tauri::command]
fn open_pc_update_download(updater: State<'_, PcUpdater>) -> Result<(), String> {
    updater.open_download()
}

#[tauri::command]
fn open_pc_update_release(updater: State<'_, PcUpdater>) -> Result<(), String> {
    updater.open_release()
}

#[tauri::command]
async fn close_to_tray(
    app: tauri::AppHandle,
    window: tauri::WebviewWindow,
    state: State<'_, AppState>,
) -> Result<(), String> {
    if state.snapshot().settings.minimize_to_tray {
        window.hide().map_err(|error| error.to_string())
    } else {
        state.disconnect(&app).await?;
        app.exit(0);
        Ok(())
    }
}

static SHOW_EVENT: std::sync::atomic::AtomicIsize = std::sync::atomic::AtomicIsize::new(0);
static INSTANCE_MUTEX: std::sync::atomic::AtomicIsize = std::sync::atomic::AtomicIsize::new(0);

#[cfg(windows)]
fn claim_single_instance() -> Result<bool, String> {
    use std::{ffi::c_void, ptr};
    const ERROR_ALREADY_EXISTS: u32 = 183;
    #[link(name = "kernel32")]
    unsafe extern "system" {
        fn CreateMutexW(attributes: *const c_void, initial_owner: i32, name: *const u16) -> isize;
        fn CreateEventW(
            attributes: *const c_void,
            manual_reset: i32,
            initial_state: i32,
            name: *const u16,
        ) -> isize;
        fn SetEvent(handle: isize) -> i32;
        fn GetLastError() -> u32;
    }
    let mutex_name: Vec<u16> = pc_update::SINGLE_INSTANCE_MUTEX_NAME
        .encode_utf16()
        .chain(std::iter::once(0))
        .collect();
    let show_name: Vec<u16> = "Local\\AnPod.ShowWindow\0".encode_utf16().collect();
    unsafe {
        let mutex = CreateMutexW(ptr::null(), 1, mutex_name.as_ptr());
        if mutex == 0 {
            return Err("无法创建 AnPod 单实例互斥锁。".into());
        }
        let exists = GetLastError() == ERROR_ALREADY_EXISTS;
        INSTANCE_MUTEX.store(mutex, std::sync::atomic::Ordering::Relaxed);
        let event = CreateEventW(ptr::null(), 0, 0, show_name.as_ptr());
        if event == 0 {
            return Err("无法创建 AnPod 显示窗口事件。".into());
        }
        SHOW_EVENT.store(event, std::sync::atomic::Ordering::Relaxed);
        if exists {
            let _ = SetEvent(event);
        }
        Ok(!exists)
    }
}

#[cfg(not(windows))]
fn claim_single_instance() -> Result<bool, String> {
    Ok(true)
}

fn tray_actions(s: &AppSnapshot, remembered: bool) -> [bool; 3] {
    let idle = !s.busy
        && !s.wireless_connection_offers.active
        && !matches!(s.state.as_str(), "connecting" | "reconnecting");
    [
        idle && remembered
            && !s.can_disconnect
            && s.session_generation.is_none()
            && s.session_connection_transport.is_none()
            && s.session_serial.is_none()
            && s.session_receiver_binding.is_none(),
        idle && s.can_disconnect
            && s.output == "phone"
            && s.session_generation.is_some()
            && !matches!(s.state.as_str(), "managementOnly" | "error"),
        s.can_disconnect && (s.session_generation.is_some() || s.state == "error"),
    ]
}

struct TrayActions {
    items: [tauri::menu::MenuItem<tauri::Wry>; 3],
    enabled: std::sync::Mutex<Option<[bool; 3]>>,
}

fn sync_tray(app: &AppHandle, snapshot: &AppSnapshot) {
    if let Some(items) = app.try_state::<TrayActions>() {
        let enabled = tray_actions(
            snapshot,
            snapshot.settings.last_successful_connection.is_some(),
        );
        let mut cached = items.enabled.lock().expect("tray state");
        if *cached == Some(enabled) {
            return;
        }
        let menu = items.items.clone();
        if let Err(error) = app.run_on_main_thread(move || {
            for (item, enabled) in menu.iter().zip(enabled) {
                if let Err(error) = item.set_enabled(enabled) {
                    applog::warn("tray", "menu.update", format_args!("{error}"));
                }
            }
        }) {
            applog::warn("tray", "menu.dispatch", format_args!("{error}"));
        } else {
            *cached = Some(enabled);
        }
    }
}

#[cfg(not(test))]
fn main() {
    let default_panic_hook = std::panic::take_hook();
    std::panic::set_hook(Box::new(move |info| {
        applog::record_panic(info);
        default_panic_hook(info);
    }));
    match claim_single_instance() {
        Ok(true) => {}
        Ok(false) => return,
        Err(error) => {
            eprintln!("{error}");
            return;
        }
    }
    tauri::Builder::default()
        .manage(AppState::new())
        .manage(PcUpdater::new())
        .invoke_handler(tauri::generate_handler![
            get_snapshot,
            refresh_devices,
            list_aoa_targets,
            list_aoa_switch_targets,
            switch_aoa_mode,
            start_aoa_audio,
            select_device,
            reconnect_last,
            connect_device,
            connect_device_only,
            switch_device,
            disconnect,
            set_output,
            cancel_operation,
            update_setting,
            receiver_status,
            receiver_installed_version,
            preflight_connection,
            receiver_binding_profiles,
            answer_harmony_pairing,
            pair_usb_receiver,
            receiver_install,
            receiver_upgrade_usb,
            receiver_start,
            receiver_health,
            receiver_stop,
            receiver_update_candidate,
            network_interfaces,
            receiver_network_interfaces,
            receiver_binding_references,
            forget_harmony_binding,
            receiver_binding_reset_preview,
            receiver_reset_binding,
            discover_network_receivers,
            start_network_audio,
            query_background_trust,
            revoke_background_trust,
            set_wireless_connection_offers,
            accept_wireless_connection_offer,
            reconfigure_session,
            apply_audio_settings,
            begin_usb_direct_configuration,
            end_usb_direct_configuration,
            show_main_window,
            open_logs,
            export_diagnostics,
            check_pc_update,
            download_pc_update,
            install_pc_update,
            get_pc_update_status,
            open_pc_update_download,
            open_pc_update_release,
            close_to_tray
        ])
        .setup(|app| {
            let state = app.state::<AppState>();
            state.initialize(app.handle())?;
            if let Err(error) = startup::reconcile_launch_at_login_on_startup(
                state.snapshot().settings.launch_at_login,
            ) {
                state.log_launch_at_login_error(&error);
            }
            let hdc_app = app.handle().clone();
            tauri::async_runtime::spawn(async move {
                if let Some(state) = hdc_app.try_state::<AppState>() {
                    state.probe_hdc_path().await;
                }
            });
            let tracker_app = app.handle().clone();
            tauri::async_runtime::spawn(async move {
                if let Some(state) = tracker_app.try_state::<AppState>() {
                    state.run_adb_device_tracker(&tracker_app).await;
                }
            });
            let monitor_app = app.handle().clone();
            tauri::async_runtime::spawn(async move {
                while let Some(state) = monitor_app.try_state::<AppState>() {
                    let hidden = monitor_app
                        .get_webview_window("main")
                        .is_some_and(|window| !window.is_visible().unwrap_or(true));
                    let snapshot = state.snapshot();
                    let poll_interval = if (hidden || state.is_adb_tracker_healthy())
                        && !snapshot.can_disconnect
                        && !snapshot.wireless_connection_offers.active
                    {
                        std::time::Duration::from_secs(10)
                    } else {
                        std::time::Duration::from_secs(2)
                    };
                    tokio::time::sleep(poll_interval).await;
                    state.monitor_once(&monitor_app).await;
                }
            });
            let rate_app = app.handle().clone();
            tauri::async_runtime::spawn(async move {
                loop {
                    tokio::time::sleep(std::time::Duration::from_secs(1)).await;
                    if let Some(state) = rate_app.try_state::<AppState>() {
                        state.sample_audio_bitrate(&rate_app).await;
                        state.sample_diagnostics_timeline().await;
                    } else {
                        break;
                    }
                }
            });
            #[cfg(windows)]
            {
                let handle = SHOW_EVENT.load(std::sync::atomic::Ordering::Relaxed);
                let app_handle = app.handle().clone();
                std::thread::Builder::new()
                    .name("AnPod show window".into())
                    .spawn(move || unsafe {
                        #[link(name = "kernel32")]
                        unsafe extern "system" {
                            fn WaitForSingleObject(handle: isize, milliseconds: u32) -> u32;
                        }
                        while WaitForSingleObject(handle, 0xFFFF_FFFF) == 0 {
                            if let Some(window) = app_handle.get_webview_window("main") {
                                let _ = window.show();
                                let _ = window.set_focus();
                            }
                        }
                    })?;
            }
            let show =
                tauri::menu::MenuItem::with_id(app, "show", "打开 AnPod", true, None::<&str>)?;
            let reconnect = tauri::menu::MenuItem::with_id(
                app,
                "reconnect_last",
                "重连上次设备",
                false,
                None::<&str>,
            )?;
            let computer = tauri::menu::MenuItem::with_id(
                app,
                "switch_to_computer",
                "切回电脑",
                false,
                None::<&str>,
            )?;
            let disconnect =
                tauri::menu::MenuItem::with_id(app, "disconnect", "断开连接", true, None::<&str>)?;
            let quit = tauri::menu::MenuItem::with_id(app, "quit", "退出", true, None::<&str>)?;
            let menu = tauri::menu::Menu::with_items(
                app,
                &[&show, &reconnect, &computer, &disconnect, &quit],
            )?;
            app.manage(TrayActions {
                items: [reconnect, computer, disconnect],
                enabled: Default::default(),
            });
            sync_tray(app.handle(), &state.snapshot());
            let _tray = tauri::tray::TrayIconBuilder::new()
                .icon(
                    app.default_window_icon()
                        .expect("Tauri window icon is configured")
                        .clone(),
                )
                .menu(&menu)
                .tooltip("AnPod")
                .on_menu_event(|app, event| match event.id().as_ref() {
                    "show" => {
                        if let Some(window) = app.get_webview_window("main") {
                            let _ = window.show();
                            let _ = window.set_focus();
                        }
                    }
                    "reconnect_last" => {
                        if let Err(error) = app.emit("anpod://tray-reconnect", ()) {
                            applog::warn("tray", "reconnect", format_args!("{error}"));
                        }
                    }
                    "disconnect" | "switch_to_computer" => {
                        let switch = event.id().as_ref() == "switch_to_computer";
                        let generation = app.state::<AppState>().snapshot().session_generation;
                        let app = (*app).clone();
                        tauri::async_runtime::spawn(async move {
                            if let Some(state) = app.try_state::<AppState>() {
                                let result =
                                    state.tray_session_action(&app, generation, switch).await;
                                if let Err(error) = result {
                                    let _ = app.emit("anpod://tray-error", error);
                                    if let Some(window) = app.get_webview_window("main") {
                                        let _ = show_main_window(window);
                                    }
                                }
                            }
                        });
                    }
                    "quit" => {
                        let app = (*app).clone();
                        tauri::async_runtime::spawn(async move {
                            if let Some(state) = app.try_state::<AppState>() {
                                let _ = state.disconnect(&app).await;
                            }
                            app.exit(0);
                        });
                    }
                    _ => {}
                })
                .build(app)?;
            Ok(())
        })
        .on_window_event(|window, event| {
            if let tauri::WindowEvent::CloseRequested { api, .. } = event {
                api.prevent_close();
                let app = window.app_handle().clone();
                let label = window.label().to_owned();
                tauri::async_runtime::spawn(async move {
                    let Some(state) = app.try_state::<AppState>() else {
                        return;
                    };
                    if state.snapshot().settings.minimize_to_tray {
                        if let Some(window) = app.get_webview_window(&label) {
                            let _ = window.hide();
                        }
                    } else {
                        let _ = state.disconnect(&app).await;
                        app.exit(0);
                    }
                });
            }
        })
        .build(tauri::generate_context!())
        .expect("failed to build AnPod")
        .run(|app, event| {
            if let tauri::RunEvent::Exit = event {
                if let Some(state) = app.try_state::<AppState>() {
                    state.stop_hdc_server();
                }
            }
        });
}
