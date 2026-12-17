import { common } from '@kit.AbilityKit';
import { SettingsPage, SettingsSheet } from '../components/SettingsSheet';
import { AodSettings, aodStore, loadAodSettings } from '../model/AodSettings';
import { AodDisplay, AodWave } from '../components/AodDisplay';
import { displaySync } from '@kit.ArkGraphics2D';
import { BAR_SURFACE, CARD_SURFACE } from '../model/Material';
import { floatingSheet, isWideWindow, SHEET_BACKGROUND } from '../model/SheetLayout';
import anpod from 'libanpod_core.so';
import { KEY_CODE, KEY_ERROR, KEY_FORMAT, KEY_HOST, KEY_LOCAL_CONFIRMED, KEY_PC_CONFIRMED, KEY_STATE, ReceiverSession } from '../model/ReceiverSession';

const CARD_RADIUS = 24;

@CustomDialog
struct PairingDialog {
  controller?: CustomDialogController;
  @StorageProp(KEY_CODE) code: string = '';
  @StorageProp(KEY_PC_CONFIRMED) pcConfirmed: boolean = false;
  @StorageProp(KEY_LOCAL_CONFIRMED) localConfirmed: boolean = false;

  build() {
    Column({ space: 16 }) {
      Text($r('app.string.pairing_title'))
        .fontSize(18)
        .fontWeight(FontWeight.Medium)
        .fontColor($r('sys.color.ohos_id_color_text_primary'))
      Text(this.code)
        .fontSize(44)
        .fontWeight(FontWeight.Bold)
        .letterSpacing(8)
        .fontFamily('monospace')
        .fontColor($r('sys.color.ohos_id_color_text_primary'))
      Text($r('app.string.pairing_wait_pc'))
        .fontSize(14)
        .fontColor($r('sys.color.ohos_id_color_text_secondary'))
        .visibility(this.localConfirmed && !this.pcConfirmed ? Visibility.Visible : Visibility.Hidden)
      Row({ space: 12 }) {
        Button($r('app.string.cancel'))
          .buttonStyle(ButtonStyleMode.NORMAL)
          .height(48)
          .layoutWeight(1)
          .onClick(() => ReceiverSession.answerPairing(false))
        Button($r('app.string.confirm'))
          .buttonStyle(ButtonStyleMode.EMPHASIZED)
          .height(48)
          .layoutWeight(1)
          .enabled(!this.localConfirmed)
          .onClick(() => ReceiverSession.answerPairing(true))
      }
      .width('100%')
    }
    .padding(24)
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
    .width(Math.min(720, this.windowWidth * 0.7))
    .constraintSize({
      minHeight: this.page === SettingsPage.Aod ? this.windowHeight * 0.9 : 0,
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
  private readonly wave: AodWave = new AodWave();
  private frames?: displaySync.DisplaySync;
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
      this.settingsPage = SettingsPage.Root;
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

  sessionChanged(): void {
    this.maybeEnterAod();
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

  private playbackAvailable(): boolean {
    return this.coreState === 'connected' || this.coreState === 'playing' || this.coreState === 'paused';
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
    if (this.coreState === 'playing') {
      return $r('app.color.status_ok');
    }
    return this.coreState === 'failed' ? $r('app.color.status_error') : $r('app.color.status_idle');
  }

  @Builder
  statusCard() {
    Column({ space: 12 }) {
      Text($r('app.string.connection_card')).fontSize(16).fontWeight(FontWeight.Medium)
      Row({ space: 8 }) {
        Button($r('app.string.tab_wired'))
          .buttonStyle(this.transport === 'wired' ? ButtonStyleMode.EMPHASIZED : ButtonStyleMode.NORMAL)
          .height(48).layoutWeight(1)
          .onClick(() => { if (this.transport !== 'wired') ReceiverSession.selectMode(false); })
        Button($r('app.string.tab_wireless'))
          .buttonStyle(this.transport === 'wireless' ? ButtonStyleMode.EMPHASIZED : ButtonStyleMode.NORMAL)
          .height(48).layoutWeight(1)
          .onClick(() => { if (this.transport !== 'wireless' || this.coreState === 'stopped' ||
            this.coreState === 'failed') ReceiverSession.selectMode(true); })
      }.width('100%')
      Row({ space: 12 }) {
        Circle().width(12).height(12).fill(this.statusColor())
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
        Row({ space: 8 }) {
          Text(this.activeHost === '' ? $r('app.string.connected_pc') : $r('app.string.pc_label', this.activeHost.slice(0, 4)))
            .fontSize(14).fontColor($r('sys.color.ohos_id_color_text_secondary'))
          Text('·').fontSize(14).fontColor($r('sys.color.ohos_id_color_text_secondary'))
          Text(this.transport === 'wired' ? $r('app.string.tab_wired') : $r('app.string.tab_wireless'))
            .fontSize(14).fontColor($r('sys.color.ohos_id_color_text_secondary'))
        }
        if (!this.playbackAvailable()) {
          Button($r('app.string.disconnect')).buttonStyle(ButtonStyleMode.NORMAL).height(48)
            .onClick(() => ReceiverSession.disconnect())
        }
      }
      if (this.coreState === 'failed' && this.errorMessage !== '') {
        Text(this.errorText())
          .fontSize(14)
          .fontColor($r('sys.color.ohos_id_color_text_secondary'))
          .maxLines(3)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
      }
    }
    .width('100%')
    .alignItems(HorizontalAlign.Start)
    .padding(16)
    .borderRadius(CARD_RADIUS)
    .systemMaterial(CARD_SURFACE.material)
    .backgroundColor(CARD_SURFACE.fill)
    .backgroundBlurStyle(CARD_SURFACE.blur)
  }

  @Builder
  activityCard() {
    if (this.playbackAvailable()) {
      this.playbackCard()
    } else {
      Column({ space: 12 }) {
        if (this.transport === 'wireless') {
          if (this.bindingError) {
            Text($r('app.string.store_unavailable'))
              .fontColor($r('sys.color.ohos_id_color_text_secondary'))
          } else if (this.hosts.length === 0) {
            Text($r('app.string.pair_usb_hint')).fontSize(14)
              .fontColor($r('sys.color.ohos_id_color_text_secondary'))
          } else {
            Text($r('app.string.paired_pcs')).fontSize(16).fontWeight(FontWeight.Medium)
            // A live session is ended with Disconnect first, so a tap never drops it silently.
            ForEach(this.hosts, (id: string) => {
              Button() {
                Row() {
                  Text($r('app.string.pc_label', id.slice(0, 4)))
                    .fontSize(16)
                    .fontColor($r('sys.color.ohos_id_color_text_primary'))
                  Blank()
                  Text(this.hostState(id))
                    .fontSize(14)
                    .fontColor($r('sys.color.ohos_id_color_text_secondary'))
                }
                .width('100%')
                .padding({ left: 16, right: 16 })
              }
              .buttonStyle(ButtonStyleMode.NORMAL)
              .width('100%')
              .height(56)
              .enabled(!this.live())
              .onClick(() => { if (!this.live()) ReceiverSession.wireless(id); })
            }, (id: string) => id)
          }
        } else if (!this.live()) {
          Text($r('app.string.connect_from_pc_hint')).fontSize(14)
            .fontColor($r('sys.color.ohos_id_color_text_secondary'))
        }
      }
      .width('100%').alignItems(HorizontalAlign.Start).padding(16)
    }
  }

  @Builder
  playbackCard() {
    Column({ space: 12 }) {
      Text($r('app.string.playback_card')).fontSize(16).fontWeight(FontWeight.Medium)
      if (this.formatText !== '') {
        Text(this.formatText)
          .fontSize(14)
          .fontWeight(FontWeight.Medium)
          .fontColor($r('sys.color.ohos_id_color_text_primary'))
          .maxLines(1)
          .minFontSize(14)
          .maxFontSize(14)
          .width('100%')
      }
      if (this.coreState === 'playing') {
        AodDisplay({ settings: this.waveSettings, compact: true, wave: this.wave, sampledAtNanos: this.sampledAtNanos })
          .width('100%').height(60).borderRadius(12).backgroundColor('#202224')
      }
      Button($r('app.string.disconnect')).buttonStyle(ButtonStyleMode.NORMAL).height(48).width('100%')
        .onClick(() => ReceiverSession.disconnect())
      Button($r('app.string.aod_open')).height(48).width('100%').onClick(() => this.openAod())
    }
    .width('100%')
    .alignItems(HorizontalAlign.Start)
    .padding(16)
    .borderRadius(CARD_RADIUS)
    .systemMaterial(CARD_SURFACE.material)
    .backgroundColor(CARD_SURFACE.fill)
    .backgroundBlurStyle(CARD_SURFACE.blur)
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
        .fontSize(24)
        .fontColor([$r('sys.color.ohos_id_color_text_primary')])
    }
    .width(48)
    .height(48)
    .backgroundColor(Color.Transparent)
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
            Row() {
              Text('AnPod')
                .fontSize(26)
                .fontWeight(FontWeight.Bold)
                .fontColor($r('sys.color.ohos_id_color_text_primary'))
              Blank()
              this.settingsButton()
            }
            .width('100%')
            .height(56)
            .constraintSize({ maxWidth: isWideWindow(this.windowWidth) ? 1040 : 560 })
          }
          .width('100%')
          .padding({ left: 24 + this.safeLeft, right: 24 + this.safeRight })
        }
        .width('100%')
        .height(56 + this.safeTop)

        Scroll() {
          Column() {
            if (isWideWindow(this.windowWidth)) {
              Row({ space: 16 }) {
                Column() { this.statusCard() }.layoutWeight(2)
                Column() { this.activityCard() }.layoutWeight(3)
              }.width('100%').alignItems(VerticalAlign.Top)
            } else {
              Column({ space: 12 }) {
                this.statusCard()
                this.activityCard()
              }.width('100%')
            }
          }
          .width('100%')
          .constraintSize({ maxWidth: isWideWindow(this.windowWidth) ? 1040 : 560 })
          .padding({ top: 24, bottom: 16 })
        }.width('100%').layoutWeight(1).align(Alignment.Top)
          .padding({ left: 24 + this.safeLeft, right: 24 + this.safeRight })
      }
      .width('100%')
      .height('100%')
      .padding({ bottom: this.safeBottom })
      .onAreaChange((_old: Area, area: Area) => this.resize(Number(area.width), Number(area.height)))
    }
  }
}
