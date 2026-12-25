import { window } from '@kit.ArkUI';
import { common } from '@kit.AbilityKit';
import { audio, AVVolumePanel } from '@kit.AudioKit';
import { systemDateTime } from '@kit.BasicServicesKit';
import { displaySync } from '@kit.ArkGraphics2D';
import anpod from 'libanpod_core.so';
import { AodDisplay, AodWave } from '../components/AodDisplay';
import { aodCloseLabel, AodSettings, aodMetrics, loadAodSettings, resolveAodLanguage } from '../model/AodSettings';
import { AodGap, aodScale, VolumeDrag } from '../model/AodGeometry';
import { aodProtocol, aodStatus, KEY_STATE } from '../model/ReceiverSession';

let windowChanges: Promise<void> = Promise.resolve();
function uptime(): number {
  return systemDateTime.getUptime(systemDateTime.TimeType.STARTUP);
}

const VOLUME_GESTURE_TRAVEL = 0.60;  // share of the gesture area height spanning the whole media range

@Entry
@Component
struct Aod {
  @StorageProp('aodForeground') @Watch('syncVisibility') foreground: boolean = false;
  @StorageProp('safeBottom') safeBottom: number = 0;
  @StorageProp(KEY_STATE) state: string = 'idle';
  @StorageProp('transportPage') transport: string = 'wired';
  @State settings: AodSettings = new AodSettings();
  @State clock: string = '';
  @State sampledAtNanos: number = 0;
  @State driftSeconds: number = 0;
  @State status: string = '';
  @State metrics: string[] = [];
  @State showClose: boolean = true;
  @State k: number = 1;
  @State volumeLevel: number = -1;  // AVVolumePanel discards values outside the device range
  private readonly wave: AodWave = new AodWave();
  private shown: boolean = false;
  private active: boolean = false;
  private frames?: displaySync.DisplaySync;
  private lastTouch: number = 0;
  private nextDetails: number = 0;
  private gap: AodGap = new AodGap();
  private drag?: VolumeDrag;
  private dragY: number = 0;
  private lastVolumeMove: number = -1;
  private savedWindow?: window.Window;
  private savedKeepOn: boolean = false;
  private savedOrientation: window.Orientation = window.Orientation.UNSPECIFIED;
  private visibleBars: window.SpecificSystemBar[] = [];

  onPageShow(): void {
    AppStorage.setOrCreate('aodDismissed', true);
    this.settings = loadAodSettings(this.getUIContext().getHostContext() as common.UIAbilityContext);
    this.shown = true;
    this.syncVisibility();
  }

  onPageHide(): void {
    this.shown = false;
    this.syncVisibility();
  }

  aboutToDisappear(): void { this.onPageHide(); }

  onBackPress(): boolean {
    AppStorage.setOrCreate('aodDismissed', true);
    return false;
  }

  pageTransition() {
    PageTransitionEnter({ duration: 260, curve: Curve.EaseOut }).opacity(0)
    PageTransitionExit({ duration: 220, curve: Curve.EaseIn }).opacity(0)
  }

  private close(): void {
    AppStorage.setOrCreate('aodDismissed', true);
    this.getUIContext().getRouter().back();
  }

  private syncVisibility(): void {
    const visible = this.shown && this.foreground;
    if (visible === this.active) return;
    this.active = visible;
    if (visible) {
      this.lastTouch = uptime();
      this.nextDetails = 0;
      const frames = displaySync.create();
      frames.setExpectedFrameRateRange({ min: 30, max: 60, expected: 60 });
      frames.on('frame', () => this.tick());
      frames.start();
      this.frames = frames;
      this.tick();
    } else {
      this.stopFrames();
    }
    windowChanges = windowChanges.then(() => this.applyWindow(visible))
      .catch((e: Error) => console.error('AOD window: ' + e.message.slice(0, 200)));
  }

  private stopFrames(): void {
    this.frames?.off('frame');
    this.frames?.stop();
    this.frames = undefined;
  }

  private async applyWindow(visible: boolean): Promise<void> {
    if (visible) {
      if (!this.active) return;
      const win = await window.getLastWindow(this.getUIContext().getHostContext() as common.UIAbilityContext);
      if (!this.active) return;
      const properties = win.getWindowProperties();
      this.savedWindow = win;
      this.savedKeepOn = properties.isKeepScreenOn;
      this.savedOrientation = win.getPreferredOrientation();
      this.visibleBars = [];
      if (win.getWindowAvoidArea(window.AvoidAreaType.TYPE_SYSTEM).topRect.height > 0) this.visibleBars.push('status');
      if (win.getWindowAvoidArea(window.AvoidAreaType.TYPE_NAVIGATION_INDICATOR).bottomRect.height > 0) {
        this.visibleBars.push('navigationIndicator');
      }
      await win.setPreferredOrientation(window.Orientation.AUTO_ROTATION_LANDSCAPE)  // AOD is always landscape
        .catch((e: Error) => console.error('AOD orientation: ' + e.message.slice(0, 200)));
      await win.setWindowKeepScreenOn(true);
      await Promise.all(this.visibleBars.map((bar: window.SpecificSystemBar) =>
        win.setSpecificSystemBarEnabled(bar, false).catch((e: Error) =>
          console.warn('AOD system bar ' + bar + ': ' + e.message.slice(0, 200)))));
    } else if (this.savedWindow !== undefined) {
      const win = this.savedWindow;
      this.savedWindow = undefined;
      const changes = [win.setWindowKeepScreenOn(this.savedKeepOn),
        win.setPreferredOrientation(this.savedOrientation).catch((e: Error) => console.error('AOD orientation: ' + e.message.slice(0, 200)))];
      for (const bar of this.visibleBars) changes.push(win.setSpecificSystemBarEnabled(bar, true));
      await Promise.all(changes);
    }
  }

  // Per display frame only the waveform canvas redraws; text state changes at most every 250 ms.
  private tick(): void {
    const snapshot = anpod.getAodSnapshot();
    const now = uptime();
    const status = aodStatus(this.state, snapshot.receiving);
    if (this.gap.expired(status !== 'Not connected', now)) {
      this.stopFrames();
      AppStorage.setOrCreate('aodDismissed', false);  // Index is disconnected now; the next connection may auto-enter again
      this.getUIContext().getRouter().back();
      return;
    }
    this.wave.silent = snapshot.silent;
    this.wave.left = snapshot.left;
    this.wave.right = snapshot.right;
    if (now >= this.nextDetails) {
      const date = new Date();
      this.clock = String(date.getHours()).padStart(2, '0') + ':' + String(date.getMinutes()).padStart(2, '0');
      this.status = status;
      const items = aodMetrics(this.settings, snapshot, aodProtocol(status, this.transport));
      if (items.join('|') !== this.metrics.join('|')) this.metrics = items;
      this.showClose = now - this.lastTouch < 4500;
      this.driftSeconds = Math.floor(now / 1000);  // Android drifts in 1 s steps
      this.nextDetails = now + 250;
    }
    this.sampledAtNanos = snapshot.sampledAtNanos;
  }

  private onVolumeTouch(event: TouchEvent, height: number): void {
    const touch = event.touches[0];
    if (event.type === TouchType.Down) {
      this.drag = undefined;
      this.dragY = touch.y;
      try {
        const volumes = audio.getAudioManager().getVolumeManager();
        const usage = audio.StreamUsage.STREAM_USAGE_MUSIC;
        const min = volumes.getMinVolumeByStream(usage);
        const max = volumes.getMaxVolumeByStream(usage);
        // A level just requested may not be applied yet; continue from it rather than the stale system value.
        const start = this.volumeLevel >= 0 && uptime() - this.lastVolumeMove < 1000 ?
          this.volumeLevel : volumes.getVolumeByStream(usage);
        if (max > min) {
          this.drag = new VolumeDrag(start, min, max, height * VOLUME_GESTURE_TRAVEL);
          // The panel acts only on a changed value: a first step back to the last requested level must still apply.
          this.volumeLevel = start;
        }
      } catch (e) {
        console.error('AOD volume: ' + (e instanceof Error ? e.message : String(e)).slice(0, 200));  // no gesture; volume keys still work
      }
    } else if (event.type === TouchType.Move && this.drag !== undefined) {
      const target = this.drag.move(touch.y - this.dragY);
      this.dragY = touch.y;
      if (target !== undefined) {
        this.volumeLevel = target;
        this.lastVolumeMove = uptime();
      }
    } else if (event.type === TouchType.Up || event.type === TouchType.Cancel) {
      this.drag = undefined;
    }
  }

  build() {
    Stack({ alignContent: Alignment.TopEnd }) {
      AodDisplay({ settings: this.settings, clock: this.clock, status: this.status, metrics: this.metrics,
        driftSeconds: this.driftSeconds, sampledAtNanos: this.sampledAtNanos, bottomInset: this.safeBottom, wave: this.wave })
      AVVolumePanel({ volumeLevel: this.volumeLevel }).width(1).height(1)
      Column() {
        Column().width('100%').layoutWeight(1)
          .onTouch((event: TouchEvent) => this.onVolumeTouch(event, event.target.area.height as number))
      }
      .width('33.3%').height('100%').padding({ top: 64, right: 16, bottom: 48 })
      Button() {
        Row({ space: 6 * this.k }) {
          SymbolGlyph($r('sys.symbol.xmark'))
            .fontSize(13 * this.k)
            .fontColor(['#B3FFFFFF'])
          Text(aodCloseLabel(resolveAodLanguage(this.settings.displayLanguage)))
            .fontSize(13 * this.k)
            .fontColor('#CCFFFFFF')
        }
        .padding({ left: 12 * this.k, right: 14 * this.k })
      }
      .height(36 * this.k)
      .borderRadius(18 * this.k)
      .backgroundColor('#26FFFFFF')
      .margin({ right: 14 * this.k, top: 12 * this.k })
      .opacity(this.showClose ? 1 : 0)
      .animation({ duration: 400 })
      .enabled(this.showClose)
      .onClick(() => this.close())
    }
    .width('100%').height('100%').backgroundColor(Color.Black)
    .onAreaChange((_: Area, area: Area) => { this.k = aodScale(area.width as number, area.height as number); })
    .onTouch(() => { this.lastTouch = uptime(); this.showClose = true; })
  }
}
