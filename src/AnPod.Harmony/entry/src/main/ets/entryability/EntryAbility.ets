import { AbilityConstant, UIAbility, Want, wantAgent } from '@kit.AbilityKit';
import { avSession } from '@kit.AVSessionKit';
import { backgroundTaskManager } from '@kit.BackgroundTasksKit';
import { hilog } from '@kit.PerformanceAnalysisKit';
import { display, window } from '@kit.ArkUI';
import { parseLaunchParams } from '../model/LaunchParams';
import { AvPlaybackStatus, ReceiverSession } from '../model/ReceiverSession';

const DOMAIN = 0xA0D0;

export default class EntryAbility extends UIAbility {
  private avSession?: avSession.AVSession;
  private live = false;
  private backgroundHeld = false;
  private playbackState: avSession.PlaybackState = avSession.PlaybackState.PLAYBACK_STATE_INITIAL;
  private removeAvoidListener?: () => void;
  // Start / end of the background hold run strictly in order.
  private background: Promise<void> = Promise.resolve();

  onCreate(want: Want, _launchParam: AbilityConstant.LaunchParam): void {
    ReceiverSession.initialize(this.context, {
      live: () => this.setLive(true),
      ended: () => this.setLive(false),
      playbackState: (state: AvPlaybackStatus) => this.setPlaybackState(state)
    });
    if (parseLaunchParams(want.parameters) === undefined) {
      ReceiverSession.restore();
    } else {
      this.launch(want);
    }
  }

  onNewWant(want: Want, _launchParam: AbilityConstant.LaunchParam): void {
    this.launch(want);
  }

  // Closing the app is a manual disconnect: USER_STOPPED, the PC does not reconnect (wired or wireless).
  onDestroy(): void {
    ReceiverSession.closeApp();
    this.setLive(false);
  }

  onForeground(): void {
    AppStorage.setOrCreate('aodForeground', true);
    if (this.live && !this.backgroundHeld) {
      this.background = this.background.then(() => this.live ? this.holdBackground() : Promise.resolve());
    }
  }

  onBackground(): void {
    AppStorage.setOrCreate('aodForeground', false);
  }

  onWindowStageDestroy(): void {
    this.removeAvoidListener?.();
    this.removeAvoidListener = undefined;
    AppStorage.setOrCreate('aodForeground', false);
  }

  onWindowStageCreate(windowStage: window.WindowStage): void {
    // Content under the system bars; pages keep their controls inside the safe area.
    const main = windowStage.getMainWindowSync();
    main.setWindowLayoutFullScreen(true).catch((e: Error) => {
      hilog.error(DOMAIN, 'AnPod', 'full screen layout failed: %{public}s', e.message.slice(0, 200));
    });
    // Bar heights in vp: pages pad their controls by these.
    const publish = () => {
      const density = display.getDefaultDisplaySync().densityPixels;
      const system = main.getWindowAvoidArea(window.AvoidAreaType.TYPE_SYSTEM);
      const cutout = main.getWindowAvoidArea(window.AvoidAreaType.TYPE_CUTOUT);
      AppStorage.setOrCreate('safeTop', Math.max(system.topRect.height, cutout.topRect.height) / density);
      AppStorage.setOrCreate('safeLeft', Math.max(system.leftRect.width, cutout.leftRect.width) / density);
      AppStorage.setOrCreate('safeRight', Math.max(system.rightRect.width, cutout.rightRect.width) / density);
      AppStorage.setOrCreate('safeBottom',
        main.getWindowAvoidArea(window.AvoidAreaType.TYPE_NAVIGATION_INDICATOR).bottomRect.height / density);
    };
    publish();
    main.on('avoidAreaChange', publish);
    this.removeAvoidListener = () => main.off('avoidAreaChange', publish);
    windowStage.loadContent('pages/Index');
  }

  // Started by the PC (hdc shell aa start --ps port/hostId/launchToken); anything invalid is ignored.
  private launch(want: Want): void {
    const params = parseLaunchParams(want.parameters);
    if (params === undefined) {
      return;
    }
    ReceiverSession.start(params);
  }

  private setLive(live: boolean): void {
    if (live === this.live && (!live || this.backgroundHeld)) {
      return;
    }
    this.live = live;
    this.background = this.background.then(() => live ? this.holdBackground() : this.releaseBackground());
  }

  private setPlaybackState(state: AvPlaybackStatus): void {
    const next = state === 'playing' ? avSession.PlaybackState.PLAYBACK_STATE_PLAY :
      state === 'paused' ? avSession.PlaybackState.PLAYBACK_STATE_PAUSE :
      avSession.PlaybackState.PLAYBACK_STATE_STOP;
    if (next === this.playbackState) {
      return;
    }
    this.playbackState = next;
    this.background = this.background.then(() => this.syncPlaybackState());
  }

  private async syncPlaybackState(): Promise<void> {
    const session = this.avSession;
    if (session === undefined) {
      return;
    }
    try {
      await session.setAVPlaybackState({ state: this.playbackState });
    } catch (e) {
      hilog.warn(DOMAIN, 'AnPod', 'setAVPlaybackState: %{public}s', JSON.stringify(e));
    }
  }

  private async holdBackground(): Promise<void> {
    if (this.backgroundHeld) {
      return;
    }
    try {
      if (this.avSession === undefined) {
        const session = await avSession.createAVSession(this.context, 'AnPod', 'audio');
        this.avSession = session;
        await session.setAVMetadata({ assetId: 'anpod', title: 'AnPod' });
        await session.activate();
        await this.syncPlaybackState();
      }
      const agent = await wantAgent.getWantAgent({
        wants: [{ bundleName: this.context.abilityInfo.bundleName, abilityName: this.context.abilityInfo.name }],
        actionType: wantAgent.OperationType.START_ABILITY,
        requestCode: 0,
        actionFlags: [wantAgent.WantAgentFlags.UPDATE_PRESENT_FLAG]
      });
      await backgroundTaskManager.startBackgroundRunning(this.context,
        backgroundTaskManager.BackgroundMode.AUDIO_PLAYBACK, agent);
      this.backgroundHeld = true;
    } catch (e) {
      hilog.error(DOMAIN, 'AnPod', 'background hold failed: %{public}s', JSON.stringify(e));
    }
  }

  private async releaseBackground(): Promise<void> {
    this.backgroundHeld = false;
    this.playbackState = avSession.PlaybackState.PLAYBACK_STATE_STOP;
    try {
      await backgroundTaskManager.stopBackgroundRunning(this.context);
    } catch (e) {
      hilog.warn(DOMAIN, 'AnPod', 'stopBackgroundRunning: %{public}s', JSON.stringify(e));
    }
    const session = this.avSession;
    this.avSession = undefined;
    if (session !== undefined) {
      try {
        await session.setAVPlaybackState({ state: avSession.PlaybackState.PLAYBACK_STATE_STOP });
        await session.deactivate();
        await session.destroy();
      } catch (e) {
        hilog.warn(DOMAIN, 'AnPod', 'AVSession release: %{public}s', JSON.stringify(e));
      }
    }
  }
}
