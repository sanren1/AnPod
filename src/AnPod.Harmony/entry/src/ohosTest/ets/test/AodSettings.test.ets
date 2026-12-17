import { describe, it, expect } from '@ohos/hypium';
import { application } from '@kit.AbilityKit';
import { preferences } from '@kit.ArkData';
import {
  aodCloseLabel, aodMetrics, AodSettings, aodStatusLabel, OnceGate, limitMetrics, metricCount, migrateAodSettings,
  resolveAodLanguage
} from '../../../main/ets/model/AodSettings';

import { clockFace } from '../../../main/ets/model/AodGeometry';

export default function aodSettingsTest() {
  describe('AodSettings', () => {
    it('android_keys_defaults_and_persisted_selection', 0, async () => {
      const context = await application.createModuleContext(application.getApplicationContext(), 'entry');
      const name = 'aod_settings_test';
      const store = preferences.getPreferencesSync(context, { name: name });
      try {
        store.clearSync();
        const defaults = AodSettings.read(store);
        expect(defaults.enabled).assertFalse();
        expect(defaults.clockWeightLevel).assertEqual(9);
        expect(defaults.waveformWeightLevel).assertEqual(3);
        expect(defaults.showProtocol).assertTrue();
        expect(defaults.showAudioFormat).assertFalse();
        defaults.enabled = true;
        defaults.clockScale = 114;
        defaults.showAudioFormat = true;
        defaults.save(store);
        expect(store.getSync('aod_clock_scale', 0)).assertEqual(114);
        await preferences.removePreferencesFromCache(context, name);
        const restored = AodSettings.read(preferences.getPreferencesSync(context, { name: name }));
        expect(restored.enabled).assertTrue();
        expect(restored.clockScale).assertEqual(114);
        expect(restored.showAudioFormat).assertTrue();
      } finally {
        await preferences.deletePreferences(context, name);
      }
    });
    it('clock_font_keeps_android_values_adds_system_font_and_drops_unknown', 0, async () => {
      const context = await application.createModuleContext(application.getApplicationContext(), 'entry');
      const name = 'aod_font_test';
      const store = preferences.getPreferencesSync(context, { name: name });
      try {
        store.clearSync();
        expect(AodSettings.read(store).clockFont).assertEqual(0);
        for (const value of [0, 1, 2, 3, 4]) {
          store.putSync('aod_clock_font', value);
          expect(AodSettings.read(store).clockFont).assertEqual(value);
        }
        const saved = AodSettings.read(store);
        saved.clockFont = 4;
        saved.save(store);
        expect(store.getSync('aod_clock_font', -1)).assertEqual(4);
        for (const value of [5, -1, 2.5]) {
          store.putSync('aod_clock_font', value);
          expect(AodSettings.read(store).clockFont).assertEqual(0);
        }
        store.putSync('aod_clock_font', 'serif');
        expect(AodSettings.read(store).clockFont).assertEqual(0);
      } finally {
        await preferences.deletePreferences(context, name);
      }
    });
    it('preview_font_restores_after_closing_settings', 0, async () => {
      const context = await application.createModuleContext(application.getApplicationContext(), 'entry');
      const name = 'aod_preview_font_test';
      try {
        const store = preferences.getPreferencesSync(context, { name: name });
        const settings = AodSettings.read(store);
        settings.clockFont = 4;
        settings.save(store);
        await preferences.removePreferencesFromCache(context, name);
        const reopened = AodSettings.read(preferences.getPreferencesSync(context, { name: name }));
        expect(reopened.clockFont).assertEqual(4);
        expect(clockFace(reopened.clockFont, reopened.clockWeightLevel).family).assertEqual('HarmonyOS Sans');
      } finally {
        await preferences.deletePreferences(context, name);
      }
    });
    it('metrics_limited_to_five_in_settings_order_and_written_back', 0, async () => {
      const all = new AodSettings();
      all.showAudioFormat = true;
      all.showUnderruns = true;
      all.showOutputEngine = true;
      expect(metricCount(all)).assertEqual(7);
      expect(limitMetrics(all)).assertTrue();
      expect(metricCount(all)).assertEqual(5);
      expect(all.showAudioFormat).assertTrue();  // the fifth enabled item
      expect(all.showUnderruns).assertFalse();
      expect(all.showOutputEngine).assertFalse();
      expect(limitMetrics(all)).assertFalse();
      const sparse = new AodSettings();
      sparse.showProtocol = false;
      sparse.showUnderruns = true;
      sparse.showOutputEngine = true;
      expect(limitMetrics(sparse)).assertFalse();  // 5 enabled: untouched
      const context = await application.createModuleContext(application.getApplicationContext(), 'entry');
      const name = 'aod_limit_test';
      const store = preferences.getPreferencesSync(context, { name: name });
      try {
        store.clearSync();
        for (const key of ['aod_show_protocol', 'aod_show_receive_rate', 'aod_show_buffer', 'aod_show_loss',
          'aod_show_audio_format', 'aod_show_underruns', 'aod_show_output_engine']) store.putSync(key, true);
        store.putSync('aod_clock_scale', 111);
        store.putSync('wireless', true);
        const read = AodSettings.read(store);
        expect(metricCount(read)).assertEqual(5);
        expect(store.getSync('aod_show_buffer', false)).assertTrue();
        expect(store.getSync('aod_show_loss', false)).assertTrue();
        expect(store.getSync('aod_show_audio_format', false)).assertTrue();  // the fifth enabled item stays
        expect(store.getSync('aod_show_underruns', true)).assertFalse();
        expect(store.getSync('aod_show_output_engine', true)).assertFalse();
        expect(store.getSync('aod_clock_scale', 0)).assertEqual(111);
        expect(store.getSync('wireless', false)).assertTrue();
        expect(metricCount(AodSettings.read(store))).assertEqual(5);
      } finally {
        await preferences.deletePreferences(context, name);
      }
    });
    it('once_gate_runs_step_once', 0, () => {
      const gate = new OnceGate();
      let runs = 0;
      gate.run(() => { runs++; });
      gate.run(() => { runs++; });
      expect(runs).assertEqual(1);
    });
    it('draft_store_moves_into_receiver_store_once', 0, async () => {
      const context = await application.createModuleContext(application.getApplicationContext(), 'entry');
      const legacy = preferences.getPreferencesSync(context, { name: 'aod_legacy_test' });
      const store = preferences.getPreferencesSync(context, { name: 'aod_store_test' });
      try {
        legacy.clearSync();
        store.clearSync();
        expect(migrateAodSettings(legacy, store)).assertFalse();
        legacy.putSync('aod_clock_scale', 113);
        legacy.putSync('aod_show_audio_format', true);
        legacy.putSync('aod_enabled', true);
        legacy.putSync('unrelated', 'x');
        store.putSync('aod_enabled', false);  // already in the receiver store: kept
        store.putSync('wireless', true);
        expect(migrateAodSettings(legacy, store)).assertTrue();
        const moved = AodSettings.read(store);
        expect(moved.clockScale).assertEqual(113);
        expect(moved.showAudioFormat).assertTrue();
        expect(moved.enabled).assertFalse();
        expect(store.getSync('wireless', false)).assertTrue();
        expect(store.hasSync('unrelated')).assertFalse();
        expect(legacy.hasSync('aod_clock_scale')).assertFalse();
        store.putSync('aod_clock_scale', 90);
        expect(migrateAodSettings(legacy, store)).assertFalse();
        expect(store.getSync('aod_clock_scale', 0)).assertEqual(90);
      } finally {
        await preferences.deletePreferences(context, 'aod_legacy_test');
        await preferences.deletePreferences(context, 'aod_store_test');
      }
    });
    it('display_language_persists_validates_and_localizes_aod_text', 0, async () => {
      const context = await application.createModuleContext(application.getApplicationContext(), 'entry');
      const name = 'aod_lang_test';
      const store = preferences.getPreferencesSync(context, { name: name });
      try {
        store.clearSync();
        expect(AodSettings.read(store).displayLanguage).assertEqual('system');
        const settings = AodSettings.read(store);
        settings.displayLanguage = 'zh';
        settings.save(store);
        await preferences.removePreferencesFromCache(context, name);
        expect(AodSettings.read(preferences.getPreferencesSync(context, { name: name })).displayLanguage).assertEqual('zh');
        store.putSync('aod_display_language', 'fr');
        expect(AodSettings.read(store).displayLanguage).assertEqual('system');
        expect(resolveAodLanguage('system', 'zh-Hans')).assertEqual('zh');
        expect(resolveAodLanguage('system', 'en-US')).assertEqual('en');
        expect(resolveAodLanguage('zh', 'en-US')).assertEqual('zh');
        expect(resolveAodLanguage('en', 'zh-Hans')).assertEqual('en');
        expect(aodStatusLabel('Receiving', 'zh')).assertEqual('正在接收');
        expect(aodStatusLabel('Not connected', 'en')).assertEqual('Not connected');
        expect(aodCloseLabel('zh')).assertEqual('退出');
        expect(aodCloseLabel('en')).assertEqual('Close');
        const zhCfg = new AodSettings();
        zhCfg.displayLanguage = 'zh';
        zhCfg.showAudioFormat = true;
        zhCfg.showUnderruns = true;
        zhCfg.showOutputEngine = true;
        const zhItems = aodMetrics(zhCfg, undefined, '—');
        expect(zhItems[0]).assertEqual('协议 —');
        expect(zhItems[1]).assertEqual('接收 —');
        expect(zhItems[2]).assertEqual('缓冲 —');
        expect(zhItems[3]).assertEqual('丢包 —');
        expect(zhItems[4]).assertEqual('格式 —');
        expect(zhItems[5]).assertEqual('欠载 —');
        expect(zhItems[6]).assertEqual('引擎 —');
        zhCfg.displayLanguage = 'en';
        const enItems = aodMetrics(zhCfg, undefined, '—');
        expect(enItems[0]).assertEqual('Protocol —');
        expect(enItems[1]).assertEqual('Recv —');
        expect(enItems[2]).assertEqual('Buffer —');
        expect(enItems[3]).assertEqual('Loss —');
        expect(enItems[4]).assertEqual('Format —');
        expect(enItems[5]).assertEqual('Underruns —');
        expect(enItems[6]).assertEqual('Engine —');
      } finally {
        await preferences.deletePreferences(context, name);
      }
    });
  });
}
