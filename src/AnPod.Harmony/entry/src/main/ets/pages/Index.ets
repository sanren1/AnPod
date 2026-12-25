import { common } from '@kit.AbilityKit';
import { SettingsPage, SettingsSheet } from '../components/SettingsSheet';
import { AodSettings, aodStore, loadAodSettings } from '../model/AodSettings';
import { AodDisplay, AodWave } from '../components/AodDisplay';
import { displaySync } from '@kit.ArkGraphics2D';
import { BAR_SURFACE, CARD_SURFACE } from '../model/Material';
import { floatingSheet, isWideWindow, SHEET_BACKGROUND } from '../model/SheetLayout';
import anpod, { AodSnapshot } from 'libanpod_core.so';
import { KEY_CODE, KEY_ERROR, KEY_FORMAT, KEY_HOST, KEY_LOCAL_CONFIRMED, KEY_PC_CONFIRMED, KEY_STATE, ReceiverSession } from '../model/ReceiverSession';

const CARD_RADIUS = 24;

function formatPairingCode(code: string): string {
  if (code.length === 6) {
    return `${code.slice(0, 3)} ${code.slice(3)}`;
  }
  return code;
}

@CustomDialog
struct PairingDialog {
  controller?: CustomDialogController;
  @StorageProp(KEY_CODE) code: string = '';
  @StorageProp(KEY_PC_CONFIRMED) pcConfirmed: boolean = false;
  @StorageProp(KEY_LOCAL_CONFIRMED) localConfirmed: boolean = false;

  build() {
    Column({ space: 16 }) {
      Column({ space: 6 }) {
        Stack() {
          Circle().width(44).height(44).fill($r('app.color.metric_chip_bg'))
          SymbolGlyph($r('sys.symbol.link'))
            .fontSize(22)
            .fontColor([$r('app.color.status_connecting')])
        }
        Text($r('app.string.pairing_title'))
          .fontSize(20)
          .fontWeight(FontWeight.Bold)
          .fontColor($r('sys.color.ohos_id_color_text_primary'))
        Text($r('app.string.pairing_subtitle'))
          .fontSize(13)
          .fontColor($r('sys.color.ohos_id_color_text_secondary'))
          .textAlign(TextAlign.Center)
      }
      .width('100%')
      .alignItems(HorizontalAlign.Center)

      Column() {
        Text(formatPairingCode(this.code))
          .fontSize(38)
          .fontWeight(FontWeight.Bold)
          .letterSpacing(6)
          .fontFamily('monospace')
          .fontColor($r('sys.color.ohos_id_color_text_primary'))
      }
      .width('100%')
      .padding({ top: 16, bottom: 16, left: 12, right: 12 })
      .borderRadius(18)
      .backgroundColor($r('app.color.metric_chip_bg'))
      .alignItems(HorizontalAlign.Center)

      Row({ space: 8 }) {
        if (this.localConfirmed && !this.pcConfirmed) {
          LoadingProgress().width(16).height(16).color($r('app.color.status_connecting'))
          Text($r('app.string.pairing_wait_pc'))
            .fontSize(13)
            .fontColor($r('sys.color.ohos_id_color_text_secondary'))
        } else if (this.pcConfirmed && !this.localConfirmed) {
          Circle().width(8).height(8).fill($r('app.color.status_ok'))
          Text($r('app.string.pairing_pc_ready'))
            .fontSize(13)
            .fontColor($r('app.color.status_ok'))
        } else {
          Text(' ').fontSize(13)
        }
      }
      .height(20)
      .justifyContent(FlexAlign.Center)
      .width('100%')

      Row({ space: 12 }) {
        Button($r('app.string.cancel'))
          .buttonStyle(ButtonStyleMode.NORMAL)
          .height(46)
          .layoutWeight(1)
          .onClick(() => ReceiverSession.answerPairing(false))
        Button($r('app.string.confirm'))
          .buttonStyle(ButtonStyleMode.EMPHASIZED)
          .height(46)
          .layoutWeight(1)
          .enabled(!this.localConfirmed)
          .onClick(() => ReceiverSession.answerPairing(true))
      }
      .width('100%')
    }
    .padding(24)
    .borderRadius(28)
    .backgroundColor(SHEET_BACKGROUND)
  }
}

// Some landscape phone windows apply the bottom-sheet geometry to bindSheet.
@CustomDialog
struct CenteredSettings {
  controller?: CustomDialogController;
  @Link page: SettingsPage;
  @StorageProp('receiverWindowWidth') windowWidth: number = 0;
  @StorageProp('receiverWindowHeight') windowHeight: number = 0;
  openAod: () => void = () => {};
  close: () => void = () => {};
  hostState: (id: string) => ResourceStr = () => '';

  build() {
    Column() {
      SettingsSheet({ page: $page, wide: true, maxHeight: this.windowHeight * 0.9,
        openAod: this.openAod, close: this.close, hostState: this.hostState })
    }
    .width(Math.min(720, this.windowWidth * 0.72))
    .constraintSize({
      minHeight: this.page === SettingsPage.Aod ? this.windowHeight * 0.88 : 0,
      maxHeight: this.windowHeight * 0.9
    })
    .borderRadius(28)
    .clip(true)
    .backgroundColor(SHEET_BACKGROUND)
  }
}

@Entry
@Component
struct Index {
  @StorageProp(KEY_STATE) @Watch('sessionChanged') coreState: string = 'idle';
  @StorageProp(KEY_FORMAT) formatText: string = '';
  @StorageProp(KEY_ERROR) errorMessage: string = '';
  @StorageProp(KEY_HOST) activeHost: string = '';
  @StorageProp(KEY_CODE) @Watch('onPairingCode') pairingCode: string = '';
  @StorageProp('transportPage') @Watch('reloadBindings') transport: string = 'wired';
  @State hosts: string[] = [];
  @State bindingError: boolean = false;
  @StorageLink('receiverWindowWidth') windowWidth: number = 0;
  @StorageLink('receiverWindowHeight') windowHeight: number = 0;
  @State sampledAtNanos: number = 0;
  @State waveSettings: AodSettings = new AodSettings();
  @State liveBufferText: string = '—';
  @State liveRateText: string = '—';
  @State liveLossText: string = '—';
  @State liveUnderrunText: string = '—';
  private readonly wave: AodWave = new AodWave();
  private frames?: displaySync.DisplaySync;
  private lastMetricsAtMs: number = 0;
  @StorageProp('safeTop') safeTop: number = 0;
  @StorageProp('safeBottom') safeBottom: number = 0;
  @StorageProp('safeLeft') safeLeft: number = 0;
  @StorageProp('safeRight') safeRight: number = 0;
  @State settingsOpen: boolean = false;
  @State settingsPage: SettingsPage = SettingsPage.Root;
  @StorageProp('aodForeground') @Watch('sessionChanged') foreground: boolean = false;
  private pageVisible: boolean = false;
  private centeredSettingsOpen: boolean = false;
  private reopenSettings: boolean = false;
  private dialogOpen: boolean = false;
  private dialog: CustomDialogController = new CustomDialogController({
    builder: PairingDialog(),
    customStyle: true,
    alignment: DialogAlignment.Center,
    autoCancel: false,
    // Back and outside taps do not dismiss it: the user answers with a button.
    onWillDismiss: () => {}
  });

  private centeredSettings: CustomDialogController = new CustomDialogController({
    builder: CenteredSettings({ page: $settingsPage,
      openAod: () => this.openAod(), close: (): void => { this.centeredSettings.close(); }, hostState: (id: string) => this.hostState(id) }),
    alignment: DialogAlignment.Center,
    customStyle: true,
    autoCancel: true,
    onWillDisappear: () => { this.centeredSettingsOpen = false; },
    onDidDisappear: () => this.onSettingsClosed(),
    onWillDismiss: (action: DismissDialogAction) => {
      if (!this.settingsBack(action.reason)) action.dismiss();
    }
  });

  private onSettingsClosed(): void {
    this.centeredSettingsOpen = false;
    if (this.reopenSettings) {
      this.reopenSettings = false;
      this.showSettings();
      return;
    }
    this.waveSettings = loadAodSettings(this.getUIContext().getHostContext() as common.UIAbilityContext);
    this.settingsPage = SettingsPage.Root;
    this.reloadBindings();
    this.maybeEnterAod();
  }

  private showSettings(): void {
    if (isWideWindow(this.windowWidth)) {
      this.centeredSettingsOpen = true;
      this.centeredSettings.open();
    } else {
      this.settingsOpen = true;
    }
  }

  private resize(width: number, height: number): void {
    this.windowWidth = width;
    this.windowHeight = height;
    if (this.reopenSettings) return;
    if (this.centeredSettingsOpen && !isWideWindow(width)) {
      this.reopenSettings = true;
      this.centeredSettings.close();
    } else if (this.settingsOpen && isWideWindow(width)) {
      this.reopenSettings = true;
      this.settingsOpen = false;
    }
  }

  private settingsBack(reason: DismissReason): boolean {
    if (reason === DismissReason.PRESS_BACK && this.settingsPage !== SettingsPage.Root) {
      this.getUIContext().animateTo({ duration: 220, curve: Curve.FastOutSlowIn }, () => {
        this.settingsPage = SettingsPage.Root;
      });
      return true;
    }
    return false;
  }

  onPairingCode(): void {
    if (this.pairingCode !== '' && !this.dialogOpen) {
      this.dialogOpen = true;
      this.dialog.open();
    } else if (this.pairingCode === '' && this.dialogOpen) {
      this.dialogOpen = false;
      this.dialog.close();
    }
  }

  aboutToAppear(): void {
    this.onPairingCode();
  }

  onPageHide(): void {
    this.pageVisible = false;
    this.stopWave();
  }

  private stopWave(): void {
    this.frames?.off('frame');
    this.frames?.stop();
    this.frames = undefined;
    this.wave.silent = true;
  }

  private resetLiveMetrics(): void {
    this.liveBufferText = '—';
    this.liveRateText = '—';
    this.liveLossText = '—';
    this.liveUnderrunText = '—';
    this.lastMetricsAtMs = 0;
  }

  private updateLiveMetricsFromSnapshot(snapshot: AodSnapshot, force: boolean = false): void {
    const now = Date.now();
    if (!force && now - this.lastMetricsAtMs < 250) return;
    this.lastMetricsAtMs = now;
    this.liveBufferText = snapshot.bufferMs === undefined ? '—' : `${snapshot.bufferMs.toFixed(0)} ms`;
    const bps = snapshot.bitsPerSecond;
    this.liveRateText = bps === undefined ? '—' :
      bps >= 1000000 ? `${(bps / 1000000).toFixed(2)} Mbps` : `${(bps / 1000).toFixed(0)} kbps`;
    this.liveLossText = snapshot.lossPercent === undefined ? '—' : `${snapshot.lossPercent.toFixed(1)}%`;
    this.liveUnderrunText = snapshot.underruns === undefined ? '—' : `${snapshot.underruns}`;
  }

  private refreshLiveMetrics(force: boolean = false): void {
    try {
      this.updateLiveMetricsFromSnapshot(anpod.getAodSnapshot(), force);
    } catch (_e) {
      this.resetLiveMetrics();
    }
  }

  sessionChanged(): void {
    this.maybeEnterAod();
    if (!this.playbackAvailable()) {
      this.resetLiveMetrics();
    } else if (this.pageVisible && this.foreground) {
      this.refreshLiveMetrics(true);
    }
    if (!this.pageVisible || !this.foreground || this.coreState !== 'playing') {
      this.stopWave();
    } else if (this.frames === undefined) {
      const frames = displaySync.create();
      frames.setExpectedFrameRateRange({ min: 30, max: 60, expected: 60 });
      frames.on('frame', () => {
        const snapshot = anpod.getAodSnapshot();
        this.wave.silent = snapshot.silent;
        this.wave.left = snapshot.left;
        this.wave.right = snapshot.right;
        this.sampledAtNanos = snapshot.sampledAtNanos;
        this.updateLiveMetricsFromSnapshot(snapshot, false);
      });
      frames.start();
      this.frames = frames;
    }
  }

  maybeEnterAod(): void {
    if (!this.pageVisible || !this.foreground || (this.coreState !== 'connected' && this.coreState !== 'playing') ||
      AppStorage.get<boolean>('aodDismissed') === true) return;
    const context = this.getUIContext().getHostContext() as common.UIAbilityContext;
    if (aodStore(context).getSync('aod_enabled', false) !== true) return;
    this.openAod();
  }

  // An open settings sheet would cover the AOD page, so it closes first (also on auto-entry at connect).
  // Marked dismissed before the push so the sheet's onDisappear cannot enter AOD a second time.
  openAod(): void {
    AppStorage.setOrCreate('aodDismissed', true);
    this.reopenSettings = false;
    this.settingsOpen = false;
    if (this.centeredSettingsOpen) this.centeredSettings.close();
    this.getUIContext().getRouter().pushUrl({ url: 'pages/Aod' }).catch((error: Error) => {
      AppStorage.setOrCreate('aodDismissed', false);
      console.error('Cannot open AOD: ' + error.message.slice(0, 200));
    });
  }

  onPageShow(): void {
    this.pageVisible = true;
    this.waveSettings = loadAodSettings(this.getUIContext().getHostContext() as common.UIAbilityContext);
    this.reloadBindings();
    this.sessionChanged();
  }

  reloadBindings(): void {
    if (this.transport === 'wireless') {
      try {
        this.hosts = anpod.listBindings();
        this.bindingError = false;
      } catch (e) {
        this.hosts = [];
        this.bindingError = true;
      }
    }
  }

  live(): boolean {
    return this.coreState !== 'listening' && this.coreState !== 'idle' && this.coreState !== 'stopped' && this.coreState !== 'failed';
  }

  private isBusyState(): boolean {
    return this.coreState === 'searching' || this.coreState === 'connecting' ||
      this.coreState === 'pairing' || this.coreState === 'reconnecting';
  }

  private playbackAvailable(): boolean {
    return this.coreState === 'connected' || this.coreState === 'playing' || this.coreState === 'paused';
  }

  private requestTransportSwitch(wireless: boolean): void {
    if (!wireless && this.transport === 'wired') return;
    if (wireless && this.transport === 'wireless' && this.coreState !== 'stopped' && this.coreState !== 'failed') return;
    if (this.playbackAvailable()) {
      this.getUIContext().showAlertDialog({
        title: $r('app.string.switch_mode_title'),
        message: $r('app.string.switch_mode_message'),
        autoCancel: true,
        primaryButton: { value: $r('app.string.cancel'), action: () => {} },
        secondaryButton: {
          value: $r('app.string.switch_mode_confirm'),
          fontColor: $r('app.color.status_error'),
          action: () => ReceiverSession.selectMode(wireless)
        }
      });
      return;
    }
    ReceiverSession.selectMode(wireless);
  }

  statusText(): Resource {
    if (!this.live() && this.transport === 'wireless' && this.hosts.length === 0 && !this.bindingError) {
      return $r('app.string.no_paired_pcs');
    }
    switch (this.coreState) {
      case 'listening':
        return $r('app.string.wireless_ready');
      case 'searching':
        return $r('app.string.wireless_searching');
      case 'connecting':
        return $r('app.string.state_connecting');
      case 'pairing':
        return $r('app.string.state_pairing');
      case 'connected':
        return $r('app.string.state_connected');
      case 'playing':
        return $r('app.string.state_playing');
      case 'paused':
        return $r('app.string.state_paused');
      case 'reconnecting':
        return $r('app.string.state_reconnecting');
      case 'failed':
        return $r('app.string.state_failed');
      default:
        return $r('app.string.state_idle');
    }
  }

  // Known causes get localized copy; anything else shows the native message as is.
  errorText(): ResourceStr {
    if (this.errorMessage.endsWith('low latency unsupported')) {
      return $r('app.string.error_low_latency');
    }
    switch (this.errorMessage) {
      case 'wireless discovery unavailable':
        return $r('app.string.error_discovery_unavailable');
      case 'wireless discovery send failed':
        return $r('app.string.error_discovery_send');
      case 'paired PC did not respond':
        return $r('app.string.error_pc_no_response');
      case 'binding store unavailable':
        return $r('app.string.store_unavailable');
      case 'cannot reach the PC on the hdc forward':
        return $r('app.string.error_hdc_unreachable');
      case 'pairing timed out':
        return $r('app.string.error_pairing_timeout');
      case 'pairing offer for an already paired PC':
        return $r('app.string.error_already_paired');
      case 'audio output cannot resume':
        return $r('app.string.error_output_resume');
      default:
        return this.errorMessage;
    }
  }

  // Real state of one paired PC: only the session's own peer is ever connecting, reconnecting or connected.
  hostState(id: string): ResourceStr {
    if (id !== this.activeHost) {
      return $r('app.string.pc_paired');
    }
    switch (this.coreState) {
      case 'searching':
      case 'connecting':
      case 'pairing':
        return $r('app.string.state_connecting');
      case 'reconnecting':
        return $r('app.string.state_reconnecting');
      case 'connected':
      case 'playing':
      case 'paused':
        return $r('app.string.state_connected');
      default:
        return $r('app.string.pc_paired');
    }
  }

  statusColor(): Resource {
    if (this.coreState === 'playing' || this.coreState === 'connected') {
      return $r('app.color.status_ok');
    }
    if (this.coreState === 'paused' || this.coreState === 'reconnecting') {
      return $r('app.color.status_warn');
    }
    if (this.coreState === 'failed') {
      return $r('app.color.status_error');
    }
    if (this.isBusyState()) {
      return $r('app.color.status_connecting');
    }
    return $r('app.color.status_idle');
  }

  @Builder
  transportSegment(label: Resource, icon: Resource, selected: boolean, onTap: () => void) {
    Row({ space: 6 }) {
      SymbolGlyph(icon)
        .fontSize(16)
        .fontColor([selected ? $r('sys.color.ohos_id_color_text_primary') : $r('sys.color.ohos_id_color_text_secondary')])
      Text(label)
        .fontSize(15)
        .fontWeight(selected ? FontWeight.Medium : FontWeight.Regular)
        .fontColor(selected ? $r('sys.color.ohos_id_color_text_primary') : $r('sys.color.ohos_id_color_text_secondary'))
    }
    .height(40)
    .layoutWeight(1)
    .justifyContent(FlexAlign.Center)
    .borderRadius(12)
    .backgroundColor(selected ? $r('app.color.segment_active') : Color.Transparent)
    .shadow(selected ? { radius: 8, color: '#14000000', offsetX: 0, offsetY: 2 } : undefined)
    .animation({ duration: 180, curve: Curve.EaseOut })
    .accessibilityGroup(true)
    .accessibilitySelected(selected)
    .onClick(onTap)
  }

  @Builder
  metricTile(label: Resource, value: () => string) {
    Column({ space: 4 }) {
      Text(label)
        .fontSize(12)
        .fontColor($r('sys.color.ohos_id_color_text_secondary'))
        .maxLines(1)
      Text(value())
        .fontSize(15)
        .fontWeight(FontWeight.Medium)
        .fontColor($r('sys.color.ohos_id_color_text_primary'))
        .maxLines(1)
        .minFontSize(12)
        .maxFontSize(15)
    }
    .layoutWeight(1)
    .padding({ top: 10, bottom: 10, left: 8, right: 8 })
    .borderRadius(14)
    .backgroundColor($r('app.color.metric_chip_bg'))
    .alignItems(HorizontalAlign.Center)
  }

  @Builder
  statusCard() {
    Column({ space: 16 }) {
      Row() {
        Text($r('app.string.connection_card'))
          .fontSize(16)
          .fontWeight(FontWeight.Medium)
          .fontColor($r('sys.color.ohos_id_color_text_primary'))
        Blank()
        Row({ space: 6 }) {
          if (this.isBusyState()) {
            LoadingProgress().width(12).height(12).color(this.statusColor())
          } else {
            Circle().width(8).height(8).fill(this.statusColor())
          }
          Text(this.transport === 'wired' ? $r('app.string.tab_wired') : $r('app.string.tab_wireless'))
            .fontSize(12)
            .fontWeight(FontWeight.Medium)
            .fontColor($r('sys.color.ohos_id_color_text_secondary'))
        }
        .padding({ left: 10, right: 10, top: 4, bottom: 4 })
        .borderRadius(999)
        .backgroundColor($r('app.color.metric_chip_bg'))
      }
      .width('100%')

      Row({ space: 4 }) {
        this.transportSegment($r('app.string.tab_wired'), $r('sys.symbol.link'),
          this.transport === 'wired', () => this.requestTransportSwitch(false))
        this.transportSegment($r('app.string.tab_wireless'), $r('sys.symbol.wifi'),
          this.transport === 'wireless', () => this.requestTransportSwitch(true))
      }
      .width('100%')
      .padding(4)
      .borderRadius(16)
      .backgroundColor($r('app.color.segment_bg'))

      Column({ space: 6 }) {
        Row({ space: 10 }) {
          if (this.isBusyState()) {
            LoadingProgress().width(18).height(18).color(this.statusColor())
          } else {
            Circle().width(10).height(10).fill(this.statusColor())
          }
          Text(this.statusText())
            .fontSize(20)
            .fontWeight(FontWeight.Medium)
            .fontColor($r('sys.color.ohos_id_color_text_primary'))
            .maxLines(1)
            .minFontSize(16)
            .maxFontSize(20)
            .layoutWeight(1)
        }
        .width('100%')

        if (this.live()) {
          Row({ space: 6 }) {
            Text(this.activeHost === '' ? $r('app.string.connected_pc') : $r('app.string.pc_label', this.activeHost.slice(0, 4)))
              .fontSize(13)
              .fontColor($r('sys.color.ohos_id_color_text_secondary'))
            Text('·').fontSize(13).fontColor($r('sys.color.ohos_id_color_text_secondary'))
            Text(this.transport === 'wired' ? $r('app.string.tab_wired') : $r('app.string.tab_wireless'))
              .fontSize(13)
              .fontColor($r('sys.color.ohos_id_color_text_secondary'))
          }
          .padding({ left: 20 })
        }
      }
      .width('100%')
      .alignItems(HorizontalAlign.Start)

      if (this.live() && !this.playbackAvailable()) {
        Button($r('app.string.disconnect'))
          .buttonStyle(ButtonStyleMode.NORMAL)
          .height(44)
          .width('100%')
          .onClick(() => ReceiverSession.disconnect())
      }

      if (!this.live() && this.transport === 'wireless' && (this.coreState === 'stopped' || this.coreState === 'failed') &&
        this.hosts.length > 0 && !this.bindingError) {
        Button($r('app.string.wireless_relisten'))
          .buttonStyle(ButtonStyleMode.EMPHASIZED)
          .height(44)
          .width('100%')
          .onClick(() => ReceiverSession.wireless(''))
      }

      if (this.coreState === 'failed' && this.errorMessage !== '') {
        Row({ space: 10 }) {
          SymbolGlyph($r('sys.symbol.exclamationmark_circle'))
            .fontSize(18)
            .fontColor([$r('app.color.status_error')])
          Text(this.errorText())
            .fontSize(13)
            .fontColor($r('app.color.status_error'))
            .maxLines(3)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
            .layoutWeight(1)
        }
        .width('100%')
        .padding({ left: 12, right: 12, top: 10, bottom: 10 })
        .borderRadius(14)
        .backgroundColor($r('app.color.error_surface'))
      }
    }
    .width('100%')
    .alignItems(HorizontalAlign.Start)
    .padding(20)
    .borderRadius(CARD_RADIUS)
    .systemMaterial(CARD_SURFACE.material)
    .backgroundColor(CARD_SURFACE.fill)
    .backgroundBlurStyle(CARD_SURFACE.blur)
    .transition(TransitionEffect.OPACITY.animation({ duration: 220, curve: Curve.EaseOut }))
  }

  @Builder
  activityCard() {
    if (this.playbackAvailable()) {
      this.playbackCard()
    } else {
      Column({ space: 14 }) {
        if (this.transport === 'wireless') {
          Row() {
            Text($r('app.string.paired_pcs'))
              .fontSize(16)
              .fontWeight(FontWeight.Medium)
              .fontColor($r('sys.color.ohos_id_color_text_primary'))
            Blank()
            if (!this.bindingError && this.hosts.length > 0) {
              Text($r('app.string.paired_count', this.hosts.length))
                .fontSize(12)
                .fontColor($r('sys.color.ohos_id_color_text_secondary'))
                .padding({ left: 10, right: 10, top: 4, bottom: 4 })
                .borderRadius(999)
                .backgroundColor($r('app.color.metric_chip_bg'))
            }
          }
          .width('100%')

          if (this.bindingError) {
            Row({ space: 10 }) {
              SymbolGlyph($r('sys.symbol.exclamationmark_circle'))
                .fontSize(18)
                .fontColor([$r('app.color.status_error')])
              Text($r('app.string.store_unavailable'))
                .fontSize(14)
                .fontColor($r('app.color.status_error'))
                .layoutWeight(1)
            }
            .width('100%')
            .padding(12)
            .borderRadius(14)
            .backgroundColor($r('app.color.error_surface'))
          } else if (this.hosts.length === 0) {
            Column({ space: 8 }) {
              Stack() {
                Circle().width(48).height(48).fill($r('app.color.metric_chip_bg'))
                SymbolGlyph($r('sys.symbol.wifi'))
                  .fontSize(22)
                  .fontColor([$r('sys.color.ohos_id_color_text_secondary')])
              }
              Text($r('app.string.no_paired_pcs'))
                .fontSize(15)
                .fontWeight(FontWeight.Medium)
                .fontColor($r('sys.color.ohos_id_color_text_primary'))
              Text($r('app.string.pair_usb_hint'))
                .fontSize(13)
                .fontColor($r('sys.color.ohos_id_color_text_secondary'))
                .textAlign(TextAlign.Center)
            }
            .width('100%')
            .padding({ top: 16, bottom: 12 })
            .alignItems(HorizontalAlign.Center)
          } else {
            // A live session is ended with Disconnect first, so a tap never drops it silently.
            Column() {
              ForEach(this.hosts, (id: string, index: number) => {
                Column() {
                  if (index > 0) {
                    Divider()
                      .strokeWidth(0.5)
                      .color($r('sys.color.ohos_id_color_list_separator'))
                      .margin({ left: 16, right: 16 })
                  }
                  Row({ space: 12 }) {
                    Stack() {
                      Circle().width(36).height(36).fill($r('app.color.metric_chip_bg'))
                      SymbolGlyph($r('sys.symbol.wifi'))
                        .fontSize(16)
                        .fontColor([id === this.activeHost ? $r('app.color.status_connecting') : $r('sys.color.ohos_id_color_text_primary')])
                    }
                    Column({ space: 2 }) {
                      Text($r('app.string.pc_label', id.slice(0, 4)))
                        .fontSize(15)
                        .fontWeight(FontWeight.Medium)
                        .fontColor($r('sys.color.ohos_id_color_text_primary'))
                      Text(!this.live() ? $r('app.string.tap_to_connect') : this.hostState(id))
                        .fontSize(12)
                        .fontColor($r('sys.color.ohos_id_color_text_secondary'))
                    }
                    .alignItems(HorizontalAlign.Start)
                    .layoutWeight(1)
                    if (!this.live()) {
                      SymbolGlyph($r('sys.symbol.chevron_forward'))
                        .fontSize(16)
                        .fontColor([$r('sys.color.ohos_id_color_text_secondary')])
                    } else if (id === this.activeHost) {
                      LoadingProgress().width(16).height(16).color($r('app.color.status_connecting'))
                    }
                  }
                  .width('100%')
                  .height(60)
                  .padding({ left: 14, right: 14 })
                  .opacity(this.live() && id !== this.activeHost ? 0.45 : 1)
                  .onClick(() => { if (!this.live()) ReceiverSession.wireless(id); })
                }
              }, (id: string) => id)
            }
            .width('100%')
            .borderRadius(16)
            .backgroundColor($r('app.color.metric_chip_bg'))
          }
        } else {
          Column({ space: 10 }) {
            Stack() {
              Circle().width(48).height(48).fill($r('app.color.metric_chip_bg'))
              if (this.isBusyState()) {
                LoadingProgress().width(24).height(24).color($r('app.color.status_connecting'))
              } else {
                SymbolGlyph($r('sys.symbol.link'))
                  .fontSize(22)
                  .fontColor([$r('sys.color.ohos_id_color_text_secondary')])
              }
            }
            Text(this.live() ? this.statusText() : $r('app.string.wired_ready_title'))
              .fontSize(16)
              .fontWeight(FontWeight.Medium)
              .fontColor($r('sys.color.ohos_id_color_text_primary'))
            Text($r('app.string.connect_from_pc_hint'))
              .fontSize(13)
              .fontColor($r('sys.color.ohos_id_color_text_secondary'))
              .textAlign(TextAlign.Center)
          }
          .width('100%')
          .padding({ top: 18, bottom: 14 })
          .alignItems(HorizontalAlign.Center)
        }
      }
      .width('100%')
      .alignItems(HorizontalAlign.Start)
      .padding(20)
      .borderRadius(CARD_RADIUS)
      .systemMaterial(CARD_SURFACE.material)
      .backgroundColor(CARD_SURFACE.fill)
      .backgroundBlurStyle(CARD_SURFACE.blur)
      .transition(TransitionEffect.OPACITY.animation({ duration: 220, curve: Curve.EaseOut }))
    }
  }

  @Builder
  playbackCard() {
    Column({ space: 14 }) {
      Row({ space: 8 }) {
        Text($r('app.string.playback_card'))
          .fontSize(16)
          .fontWeight(FontWeight.Medium)
          .fontColor($r('sys.color.ohos_id_color_text_primary'))
        Blank()
        if (this.formatText !== '') {
          Text(this.formatText)
            .fontSize(12)
            .fontWeight(FontWeight.Medium)
            .fontColor($r('sys.color.ohos_id_color_text_secondary'))
            .maxLines(1)
            .padding({ left: 10, right: 10, top: 4, bottom: 4 })
            .borderRadius(999)
            .backgroundColor($r('app.color.metric_chip_bg'))
        }
      }
      .width('100%')

      if (this.coreState === 'playing') {
        AodDisplay({ settings: this.waveSettings, compact: true, wave: this.wave, sampledAtNanos: this.sampledAtNanos })
          .width('100%')
          .height(84)
          .borderRadius(16)
          .clip(true)
          .backgroundColor($r('app.color.wave_surface'))
      }

      Row({ space: 8 }) {
        this.metricTile($r('app.string.metric_buffer'), () => this.liveBufferText)
        this.metricTile($r('app.string.metric_rate'), () => this.liveRateText)
        this.metricTile($r('app.string.metric_loss'), () => this.liveLossText)
        this.metricTile($r('app.string.metric_underruns'), () => this.liveUnderrunText)
      }
      .width('100%')

      if (this.coreState === 'paused') {
        Button() {
          Row({ space: 8 }) {
            SymbolGlyph($r('sys.symbol.play_fill'))
              .fontSize(16)
              .fontColor([Color.White])
            Text($r('app.string.resume_playback'))
              .fontSize(15)
              .fontWeight(FontWeight.Medium)
              .fontColor(Color.White)
          }
        }
        .buttonStyle(ButtonStyleMode.EMPHASIZED)
        .height(46)
        .width('100%')
        .onClick(() => ReceiverSession.resumePlayback())
      }

      Row({ space: 10 }) {
        Button() {
          Row({ space: 6 }) {
            SymbolGlyph($r('sys.symbol.clock'))
              .fontSize(16)
              .fontColor([Color.White])
            Text($r('app.string.aod_open'))
              .fontSize(15)
              .fontWeight(FontWeight.Medium)
              .fontColor(Color.White)
          }
        }
        .buttonStyle(ButtonStyleMode.EMPHASIZED)
        .height(46)
        .layoutWeight(1)
        .onClick(() => this.openAod())

        Button($r('app.string.disconnect'))
          .buttonStyle(ButtonStyleMode.NORMAL)
          .fontColor($r('app.color.status_error'))
          .height(46)
          .layoutWeight(1)
          .onClick(() => ReceiverSession.disconnect())
      }
      .width('100%')
    }
    .width('100%')
    .alignItems(HorizontalAlign.Start)
    .padding(20)
    .borderRadius(CARD_RADIUS)
    .systemMaterial(CARD_SURFACE.material)
    .backgroundColor(CARD_SURFACE.fill)
    .backgroundBlurStyle(CARD_SURFACE.blur)
    .transition(TransitionEffect.OPACITY.animation({ duration: 220, curve: Curve.EaseOut }))
  }

  @Builder
  settings() {
    SettingsSheet({ page: $settingsPage, wide: isWideWindow(this.windowWidth), maxHeight: this.windowHeight * 0.9,
      openAod: () => this.openAod(), close: () => { this.settingsOpen = false; },
      hostState: (id: string) => this.hostState(id) })
  }

  @Builder
  settingsButton() {
    Button({ type: ButtonType.Circle }) {
      SymbolGlyph($r('sys.symbol.gearshape'))
        .fontSize(22)
        .fontColor([$r('sys.color.ohos_id_color_text_primary')])
    }
    .width(44)
    .height(44)
    .backgroundColor($r('app.color.metric_chip_bg'))
    .accessibilityText($r('app.string.settings'))
    .onClick(() => this.showSettings())
    .bindSheet($$this.settingsOpen, this.settings(),
      floatingSheet(this.windowWidth, this.settingsPage === SettingsPage.Aod ? this.windowHeight * 0.9 : SheetSize.FIT_CONTENT,
        () => this.onSettingsClosed(), (action: DismissSheetAction) => {
          if (!this.settingsBack(action.reason)) action.dismiss();
        }))
  }

  build() {
    Stack() {
      Column().width('100%').height('100%').backgroundColor($r('sys.color.ohos_id_color_sub_background'))
      Column() {
        // The material layer reaches under the status bar; the controls stay below it.
        Stack({ alignContent: Alignment.Bottom }) {
          Column().width('100%').height('100%')
            .systemMaterial(BAR_SURFACE.material)
            .backgroundColor(BAR_SURFACE.fill)
            .backgroundBlurStyle(BAR_SURFACE.blur)
          Column() {
            Row({ space: 10 }) {
              Column({ space: 1 }) {
                Text('AnPod')
                  .fontSize(24)
                  .fontWeight(FontWeight.Bold)
                  .fontColor($r('sys.color.ohos_id_color_text_primary'))
                Text($r('app.string.app_subtitle'))
                  .fontSize(12)
                  .fontColor($r('sys.color.ohos_id_color_text_secondary'))
              }
              .alignItems(HorizontalAlign.Start)
              Blank()
              this.settingsButton()
            }
            .width('100%')
            .height(60)
            .constraintSize({ maxWidth: isWideWindow(this.windowWidth) ? 1040 : 560 })
          }
          .width('100%')
          .padding({ left: 24 + this.safeLeft, right: 24 + this.safeRight })
        }
        .width('100%')
        .height(60 + this.safeTop)

        Scroll() {
          Column() {
            if (isWideWindow(this.windowWidth)) {
              Row({ space: 16 }) {
                Column() { this.statusCard() }.layoutWeight(2)
                Column() { this.activityCard() }.layoutWeight(3)
              }.width('100%').alignItems(VerticalAlign.Top)
            } else {
              Column({ space: 14 }) {
                this.statusCard()
                this.activityCard()
              }.width('100%')
            }
          }
          .width('100%')
          .constraintSize({ maxWidth: isWideWindow(this.windowWidth) ? 1040 : 560 })
          .padding({ top: 20, bottom: 20 })
        }.width('100%').layoutWeight(1).align(Alignment.Top).scrollBar(BarState.Off)
          .padding({ left: 24 + this.safeLeft, right: 24 + this.safeRight })
      }
      .width('100%')
      .height('100%')
      .padding({ bottom: this.safeBottom })
      .onAreaChange((_old: Area, area: Area) => this.resize(Number(area.width), Number(area.height)))
    }
  }
}
