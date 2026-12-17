import { preferences } from '@kit.ArkData';
import { common } from '@kit.AbilityKit';
import { i18n } from '@kit.LocalizationKit';
import { AodSnapshot } from 'libanpod_core.so';

export type AodDisplayLanguage = 'system' | 'zh' | 'en';
export type ResolvedAodLanguage = 'zh' | 'en';

export function resolveAodLanguage(setting: AodDisplayLanguage, systemLang?: string): ResolvedAodLanguage {
  if (setting === 'zh' || setting === 'en') return setting;
  let lang = systemLang;
  if (lang === undefined) {
    try {
      lang = i18n.System.getSystemLanguage();
    } catch (_e) {
      lang = 'en';
    }
  }
  return lang.toLowerCase().startsWith('zh') ? 'zh' : 'en';
}

export function aodStatusLabel(status: string, lang: ResolvedAodLanguage): string {
  if (lang !== 'zh') return status;
  switch (status) {
    case 'Receiving': return '正在接收';
    case 'Connected': return '已连接';
    case 'Reconnecting': return '重连中';
    case 'Not connected': return '未连接';
    default: return status;
  }
}

export function aodCloseLabel(lang: ResolvedAodLanguage): string {
  return lang === 'zh' ? '退出' : 'Close';
}

const STORE = 'receiver';
const LEGACY_STORE = 'anpod_receiver';  // the M3 draft kept AOD settings in their own file
const KEYS = ['aod_enabled', 'aod_clock_scale', 'aod_clock_font', 'aod_clock_weight_level', 'aod_waveform_weight_level',
  'aod_show_protocol', 'aod_show_receive_rate', 'aod_show_buffer', 'aod_show_loss', 'aod_show_audio_format',
  'aod_show_underruns', 'aod_show_output_engine', 'aod_display_language'];

// One-time move of the draft's values into the receiver store; values already in the store win.
export function migrateAodSettings(legacy: preferences.Preferences, store: preferences.Preferences): boolean {
  const moved = KEYS.filter((key: string) => legacy.hasSync(key));
  if (moved.length === 0) return false;
  for (const key of moved) {
    if (!store.hasSync(key)) store.putSync(key, legacy.getSync(key, false));
  }
  store.flushSync();
  legacy.clearSync();
  legacy.flushSync();
  return true;
}

// Runs a step at most once per process (marked before the attempt: a failed move retries on the next start).
export class OnceGate {
  done: boolean = false;
  run(step: () => void): void {
    if (this.done) return;
    this.done = true;
    step();
  }
}

const migrationGate = new OnceGate();

export function aodStore(context: common.Context): preferences.Preferences {
  const store = preferences.getPreferencesSync(context, { name: STORE });
  migrationGate.run(() => migrateLegacy(context, store));
  return store;
}

function migrateLegacy(context: common.Context, store: preferences.Preferences): void {
  try {
    if (migrateAodSettings(preferences.getPreferencesSync(context, { name: LEGACY_STORE }), store)) {
      preferences.deletePreferences(context, LEGACY_STORE).catch((e: Error) => console.error('AOD prefs: ' + e.message));
    }
  } catch (e) {
    // A failed move leaves the draft file for the next start; settings read from the receiver store meanwhile.
    console.error('AOD prefs migration: ' + (e instanceof Error ? e.message : String(e)).slice(0, 200));
  }
}

export function loadAodSettings(context: common.Context): AodSettings {
  return AodSettings.read(aodStore(context));
}

export const MAX_METRICS = 5;

export function metricCount(s: AodSettings): number {
  return [s.showProtocol, s.showReceiveRate, s.showBuffer, s.showLoss, s.showAudioFormat, s.showUnderruns,
    s.showOutputEngine].filter((on: boolean) => on).length;
}

// Section 17: at most 5 detail metrics; extra enabled ones past the fifth (settings order) are switched off.
// Returns whether anything changed.
export function limitMetrics(s: AodSettings): boolean {
  let kept = 0;
  const keep = (on: boolean): boolean => on && ++kept <= MAX_METRICS;
  const before = metricCount(s);
  s.showProtocol = keep(s.showProtocol);
  s.showReceiveRate = keep(s.showReceiveRate);
  s.showBuffer = keep(s.showBuffer);
  s.showLoss = keep(s.showLoss);
  s.showAudioFormat = keep(s.showAudioFormat);
  s.showUnderruns = keep(s.showUnderruns);
  s.showOutputEngine = keep(s.showOutputEngine);
  return metricCount(s) !== before;
}

// aod_clock_font: 0 Rubik, 1 sans serif, 2 serif, 3 monospace (Android values), 4 HarmonyOS Sans.
const CLOCK_FONT_MAX = 4;

@Observed
export class AodSettings {
  enabled: boolean = false;
  clockScale: number = 100;
  clockFont: number = 0;
  clockWeightLevel: number = 9;
  waveformWeightLevel: number = 3;
  showProtocol: boolean = true;
  showReceiveRate: boolean = true;
  showBuffer: boolean = true;
  showLoss: boolean = true;
  showAudioFormat: boolean = false;
  showUnderruns: boolean = false;
  showOutputEngine: boolean = false;
  displayLanguage: AodDisplayLanguage = 'system';

  static read(store: preferences.Preferences): AodSettings {
    const value = new AodSettings();
    value.enabled = store.getSync('aod_enabled', value.enabled) as boolean;
    value.clockScale = store.getSync('aod_clock_scale', value.clockScale) as number;
    const font = store.getSync('aod_clock_font', value.clockFont);
    value.clockFont = typeof font === 'number' && Number.isInteger(font) && font >= 0 && font <= CLOCK_FONT_MAX ? font : 0;
    value.clockWeightLevel = store.getSync('aod_clock_weight_level', value.clockWeightLevel) as number;
    value.waveformWeightLevel = store.getSync('aod_waveform_weight_level', value.waveformWeightLevel) as number;
    value.showProtocol = store.getSync('aod_show_protocol', value.showProtocol) as boolean;
    value.showReceiveRate = store.getSync('aod_show_receive_rate', value.showReceiveRate) as boolean;
    value.showBuffer = store.getSync('aod_show_buffer', value.showBuffer) as boolean;
    value.showLoss = store.getSync('aod_show_loss', value.showLoss) as boolean;
    value.showAudioFormat = store.getSync('aod_show_audio_format', value.showAudioFormat) as boolean;
    value.showUnderruns = store.getSync('aod_show_underruns', value.showUnderruns) as boolean;
    value.showOutputEngine = store.getSync('aod_show_output_engine', value.showOutputEngine) as boolean;
    const lang = store.getSync('aod_display_language', value.displayLanguage);
    value.displayLanguage = lang === 'zh' || lang === 'en' || lang === 'system' ? lang : 'system';
    if (limitMetrics(value)) {
      // Write back only the metric switches; every other key stays as stored.
      store.putSync('aod_show_protocol', value.showProtocol);
      store.putSync('aod_show_receive_rate', value.showReceiveRate);
      store.putSync('aod_show_buffer', value.showBuffer);
      store.putSync('aod_show_loss', value.showLoss);
      store.putSync('aod_show_audio_format', value.showAudioFormat);
      store.putSync('aod_show_underruns', value.showUnderruns);
      store.putSync('aod_show_output_engine', value.showOutputEngine);
      store.flushSync();
    }
    return value;
  }

  save(store: preferences.Preferences): void {
    store.putSync('aod_enabled', this.enabled);
    store.putSync('aod_clock_scale', this.clockScale);
    store.putSync('aod_clock_font', this.clockFont);
    store.putSync('aod_clock_weight_level', this.clockWeightLevel);
    store.putSync('aod_waveform_weight_level', this.waveformWeightLevel);
    store.putSync('aod_show_protocol', this.showProtocol);
    store.putSync('aod_show_receive_rate', this.showReceiveRate);
    store.putSync('aod_show_buffer', this.showBuffer);
    store.putSync('aod_show_loss', this.showLoss);
    store.putSync('aod_show_audio_format', this.showAudioFormat);
    store.putSync('aod_show_underruns', this.showUnderruns);
    store.putSync('aod_show_output_engine', this.showOutputEngine);
    store.putSync('aod_display_language', this.displayLanguage);
    store.flushSync();
  }
}

// AOD footer labels localized according to displayLanguage. No snapshot (settings preview, no session): every value is "—".
export function aodMetrics(cfg: AodSettings, s: AodSnapshot | undefined, protocol: string,
  systemLang?: string): string[] {
  const zh = resolveAodLanguage(cfg.displayLanguage, systemLang) === 'zh';
  const items: string[] = [];
  if (cfg.showProtocol) items.push((zh ? '协议 ' : 'Protocol ') + protocol);
  const bps = s?.bitsPerSecond;
  if (cfg.showReceiveRate) items.push((zh ? '接收 ' : 'Recv ') + (bps === undefined ? '—' :
    bps >= 1000000 ? (bps / 1000000).toFixed(2) + ' Mbps' : (bps / 1000).toFixed(0) + ' kbps'));
  if (cfg.showBuffer) items.push((zh ? '缓冲 ' : 'Buffer ') + (s?.bufferMs === undefined ? '—' : s.bufferMs.toFixed(0) + ' ms'));
  if (cfg.showLoss) items.push((zh ? '丢包 ' : 'Loss ') + (s?.lossPercent === undefined ? '—' : s.lossPercent.toFixed(1) + '%'));
  if (cfg.showAudioFormat) items.push((zh ? '格式 ' : 'Format ') + (s?.sampleRate === undefined || s.channels === undefined ||
    s.encoding === undefined ? '—' : (s.sampleRate / 1000) + ' kHz Float32 ' + s.channels + 'ch'));
  if (cfg.showUnderruns) items.push((zh ? '欠载 ' : 'Underruns ') + (s?.underruns ?? '—'));
  if (cfg.showOutputEngine) items.push((zh ? '引擎 ' : 'Engine ') + (s?.latencyMode === undefined ? '—' :
    s.latencyMode === 'fast' ? 'OHAudio Fast' : 'OHAudio'));
  return items;
}
