import { common } from '@kit.AbilityKit';
import { display } from '@kit.ArkUI';
import { AodDisplay, AodWave } from './AodDisplay';
import {
  AodDisplayLanguage, AodSettings, aodMetrics, aodStore, loadAodSettings, MAX_METRICS, metricCount
} from '../model/AodSettings';
import { CLOCK_WEIGHTS, WAVE_LEVEL_SCALES, WAVE_POINTS } from '../model/AodGeometry';
import { SHEET_BACKGROUND } from '../model/SheetLayout';
import anpod from 'libanpod_core.so';

const CARD_RADIUS = 20;
// Index = stored aod_clock_font value.
const FONT_NAMES: ResourceStr[] = ['Rubik', $r('app.string.aod_sans'), $r('app.string.aod_serif'),
  $r('app.string.aod_mono'), $r('app.string.aod_font_system')];
const FONT_VALUES: number[] = [0, 1, 2, 3, 4];
const LANGUAGE_VALUES: AodDisplayLanguage[] = ['system', 'zh', 'en'];
const LANGUAGE_NAMES: ResourceStr[] = [
  $r('app.string.aod_lang_system'),
  $r('app.string.aod_lang_zh'),
  $r('app.string.aod_lang_en')
];

export enum SettingsPage { Root, Aod, Paired }

@Component
export struct SettingsSheet {
  @Link page: SettingsPage;
  @Prop wide: boolean = false;
  @Prop maxHeight: number = 0;
  close: () => void = () => {};
  hostState: (id: string) => ResourceStr = () => '';
  openAod: () => void = () => {};
  @State hostIds: string[] = [];
  @State unavailable: boolean = false;
  @State settings: AodSettings = new AodSettings();
  private readonly previewWave: AodWave = new AodWave();
  // Android previews the real screen in landscape: long side x short side.
  private previewWidth: number = 800;
  private previewHeight: number = 360;

  aboutToAppear(): void {
    this.settings = loadAodSettings(this.getUIContext().getHostContext() as common.Context);
    for (let i = 0; i < WAVE_POINTS; i++) {
      this.previewWave.left.push(0.22 + 0.65 * Math.pow(Math.sin(i * 0.23), 2));
    }
    this.previewWave.right = this.previewWave.left;
    const screen = display.getDefaultDisplaySync();
    this.previewWidth = Math.max(screen.width, screen.height) / screen.densityPixels;
    this.previewHeight = Math.min(screen.width, screen.height) / screen.densityPixels;
    this.load();
  }

  load(): void {
    try {
      this.hostIds = anpod.listBindings();
      this.unavailable = false;
    } catch (e) {
      this.unavailable = true;
    }
  }

  private navigateTo(target: SettingsPage): void {
    this.getUIContext().animateTo({ duration: 220, curve: Curve.FastOutSlowIn }, () => {
      this.page = target;
    });
  }

  save(): void {
    this.settings.save(aodStore(this.getUIContext().getHostContext() as common.Context));
  }

  @Builder
  rowDivider() {
    Divider()
      .strokeWidth(0.5)
      .color($r('sys.color.ohos_id_color_list_separator'))
      .margin({ left: 16, right: 16 })
  }

  @Builder
  sectionTitle(label: Resource) {
    Text(label)
      .fontSize(13)
      .fontWeight(FontWeight.Medium)
      .fontColor($r('sys.color.ohos_id_color_text_secondary'))
      .margin({ left: 8, top: 4, bottom: 2 })
  }

  @Builder
  message(text: Resource) {
    Text(text)
      .fontSize(15)
      .fontColor($r('sys.color.ohos_id_color_text_secondary'))
      .padding(24)
  }

  // Builder rows take getters: a value argument would be a stale copy after the setting changes.
  @Builder
  toggleRow(label: Resource, checked: () => boolean, changed: (value: boolean) => void, limited: boolean = false) {
    Row({ space: 12 }) {
      Text(label)
        .fontSize(15)
        .fontColor($r('sys.color.ohos_id_color_text_primary'))
        .layoutWeight(1)
      Toggle({ type: ToggleType.Switch, isOn: checked() })
        .enabled(!limited || checked() || metricCount(this.settings) < MAX_METRICS)
        .accessibilityText(label)
        .onChange((value: boolean) => { changed(value); this.save(); })
    }
    .width('100%')
    .height(52)
    .padding({ left: 16, right: 16 })
  }

  @Builder
  sliderRow(label: Resource, value: () => number, min: number, max: number, format: (value: number) => string,
    changed: (value: number) => void) {
    Column({ space: 2 }) {
      Row() {
        Text(label)
          .fontSize(14)
          .fontColor($r('sys.color.ohos_id_color_text_primary'))
          .layoutWeight(1)
        Text(format(value()))
          .fontSize(13)
          .fontWeight(FontWeight.Medium)
          .fontColor($r('sys.color.ohos_id_color_text_secondary'))
      }
      .width('100%')
      Slider({ value: value(), min: min, max: max, step: 1 })
        .width('100%')
        .accessibilityText(label)
        .onChange((v: number, mode: SliderChangeMode) => {
          changed(Math.round(v));
          if (mode === SliderChangeMode.End || mode === SliderChangeMode.Click) this.save();
        })
    }
    .width('100%')
    .padding({ left: 16, right: 16, top: 10, bottom: 4 })
  }

  // A row that opens a page inside the settings sheet.
  @Builder
  entryRow(label: Resource, detail: ResourceStr, open: () => void) {
    Row({ space: 8 }) {
      Text(label)
        .fontSize(15)
        .fontColor($r('sys.color.ohos_id_color_text_primary'))
        .layoutWeight(1)
      if (detail !== '') {
        Text(detail)
          .fontSize(13)
          .fontColor($r('sys.color.ohos_id_color_text_secondary'))
      }
      SymbolGlyph($r('sys.symbol.chevron_forward'))
        .fontSize(16)
        .fontColor([$r('sys.color.ohos_id_color_text_secondary')])
    }
    .width('100%')
    .height(54)
    .padding({ left: 16, right: 16 })
    .onClick(open)
  }

  // System settings style single choice: one card, a radio per font.
  @Builder
  fontList() {
    this.sectionTitle($r('app.string.aod_clock_font'))
    Column() {
      ForEach(FONT_VALUES, (font: number, index: number) => {
        Column() {
          if (index > 0) this.rowDivider()
          Row() {
            Text(FONT_NAMES[font])
              .fontSize(15)
              .fontColor($r('sys.color.ohos_id_color_text_primary'))
              .layoutWeight(1)
            Radio({ value: String(font), group: 'aodClockFont' })
              .checked(this.settings.clockFont === font)
              .hitTestBehavior(HitTestMode.None)
          }
          .width('100%')
          .height(50)
          .padding({ left: 16, right: 16 })
          .accessibilityGroup(true)
          .accessibilitySelected(this.settings.clockFont === font)
          .onClick(() => {
            if (this.settings.clockFont !== font) {
              this.settings.clockFont = font;
              this.save();
            }
          })
        }
      }, (font: number) => String(font))
    }
    .width('100%')
    .borderRadius(CARD_RADIUS)
    .backgroundColor($r('sys.color.comp_background_list_card'))
  }

  // Segmented selector for AOD display language: Follow system / 中文 / English.
  @Builder
  languageSelector() {
    this.sectionTitle($r('app.string.aod_display_language'))
    Row({ space: 4 }) {
      ForEach(LANGUAGE_VALUES, (lang: AodDisplayLanguage, index: number) => {
        Row() {
          Text(LANGUAGE_NAMES[index])
            .fontSize(14)
            .fontWeight(this.settings.displayLanguage === lang ? FontWeight.Medium : FontWeight.Regular)
            .fontColor(this.settings.displayLanguage === lang ?
              $r('sys.color.ohos_id_color_text_primary') : $r('sys.color.ohos_id_color_text_secondary'))
        }
        .height(36)
        .layoutWeight(1)
        .justifyContent(FlexAlign.Center)
        .borderRadius(12)
        .backgroundColor(this.settings.displayLanguage === lang ? $r('app.color.segment_active') : Color.Transparent)
        .shadow(this.settings.displayLanguage === lang ? { radius: 6, color: '#14000000', offsetX: 0, offsetY: 1 } : undefined)
        .accessibilitySelected(this.settings.displayLanguage === lang)
        .onClick(() => {
          if (this.settings.displayLanguage !== lang) {
            this.settings.displayLanguage = lang;
            this.save();
          }
        })
      }, (lang: AodDisplayLanguage) => lang)
    }
    .width('100%')
    .padding(4)
    .borderRadius(16)
    .backgroundColor($r('app.color.segment_bg'))
  }

  @Builder
  preview() {
    Column() {
      AodDisplay({ settings: this.settings, clock: '21:38', status: 'Not connected',
        metrics: aodMetrics(this.settings, undefined, '—'), wave: this.previewWave,
        previewWidth: this.previewWidth, previewHeight: this.previewHeight })
        .width('100%').height('100%')
    }
    .width('100%')
    .height('100%')
    .borderRadius(18)
    .clip(true)
    .backgroundColor(Color.Black)
    .border({ width: 1, color: '#26808080' })
  }

  @Builder
  controls() {
    Scroll() {
      Column({ space: 10 }) {
        this.languageSelector()

        this.sectionTitle($r('app.string.section_aod_appearance'))
        Column() {
          this.sliderRow($r('app.string.aod_clock_scale'), () => this.settings.clockScale, 80, 120, (v: number) => `${v}%`,
            (v: number) => { this.settings.clockScale = v; })
          this.rowDivider()
          this.sliderRow($r('app.string.aod_clock_weight'), () => this.settings.clockWeightLevel, 1, 9, (v: number) => `${CLOCK_WEIGHTS[v - 1]}`,
            (v: number) => { this.settings.clockWeightLevel = v; })
          this.rowDivider()
          this.sliderRow($r('app.string.aod_wave_weight'), () => this.settings.waveformWeightLevel, 1, 9, (v: number) => `${WAVE_LEVEL_SCALES[v - 1].toFixed(2)}×`,
            (v: number) => { this.settings.waveformWeightLevel = v; })
        }
        .width('100%')
        .borderRadius(CARD_RADIUS)
        .backgroundColor($r('sys.color.comp_background_list_card'))

        this.fontList()

        Row() {
          this.sectionTitle($r('app.string.section_aod_metrics'))
          Blank()
          Text(`${metricCount(this.settings)}/${MAX_METRICS}`)
            .fontSize(12)
            .fontWeight(FontWeight.Medium)
            .fontColor($r('sys.color.ohos_id_color_text_secondary'))
            .padding({ left: 8, right: 8, top: 2, bottom: 2 })
            .borderRadius(999)
            .backgroundColor($r('app.color.metric_chip_bg'))
        }
        .width('100%')
        .margin({ top: 4 })

        Column() {
          this.toggleRow($r('app.string.aod_protocol'), () => this.settings.showProtocol,
            (v: boolean) => { this.settings.showProtocol = v; }, true)
          this.rowDivider()
          this.toggleRow($r('app.string.aod_receive_rate'), () => this.settings.showReceiveRate,
            (v: boolean) => { this.settings.showReceiveRate = v; }, true)
          this.rowDivider()
          this.toggleRow($r('app.string.aod_buffer'), () => this.settings.showBuffer,
            (v: boolean) => { this.settings.showBuffer = v; }, true)
          this.rowDivider()
          this.toggleRow($r('app.string.aod_loss'), () => this.settings.showLoss,
            (v: boolean) => { this.settings.showLoss = v; }, true)
          this.rowDivider()
          this.toggleRow($r('app.string.aod_audio_format'), () => this.settings.showAudioFormat,
            (v: boolean) => { this.settings.showAudioFormat = v; }, true)
          this.rowDivider()
          this.toggleRow($r('app.string.aod_underruns'), () => this.settings.showUnderruns,
            (v: boolean) => { this.settings.showUnderruns = v; }, true)
          this.rowDivider()
          this.toggleRow($r('app.string.aod_output_engine'), () => this.settings.showOutputEngine,
            (v: boolean) => { this.settings.showOutputEngine = v; }, true)
        }
        .width('100%')
        .borderRadius(CARD_RADIUS)
        .backgroundColor($r('sys.color.comp_background_list_card'))
      }.width('100%').padding({ bottom: 16 }).alignItems(HorizontalAlign.Start)
    }.width('100%').height('100%').scrollBar(BarState.Off)
  }

  @Builder
  options() {
    Column() {
      Column() { this.preview() }
        .width('100%')
        .height(this.wide ? Math.min(220, Math.max(170, this.maxHeight * 0.34)) : Math.max(150, this.maxHeight * 0.28))
        .margin({ bottom: 12 })
      Column() { this.controls() }.width('100%').layoutWeight(1)
    }.width('100%').height('100%').padding({ left: 16, right: 16 })
  }

  // Forgetting cannot be undone (the PC must pair again), so it asks first.
  confirmForget(hostId: string): void {
    this.getUIContext().showAlertDialog({
      title: $r('app.string.forget_title'),
      message: $r('app.string.forget_message'),
      autoCancel: true,
      primaryButton: { value: $r('app.string.cancel'), action: () => {} },
      secondaryButton: {
        value: $r('app.string.forget'), fontColor: $r('app.color.status_error'),
        action: () => {
          anpod.forgetBinding(hostId);
          this.load();
        }
      }
    });
  }

  @Builder
  pairedPcs() {
    Scroll() {
      Column() {
        if (this.unavailable) {
          this.message($r('app.string.store_unavailable'))
        } else if (this.hostIds.length === 0) {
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
          .padding({ top: 28, bottom: 28, left: 16, right: 16 })
          .borderRadius(CARD_RADIUS)
          .backgroundColor($r('sys.color.comp_background_list_card'))
        } else {
          Column() {
            ForEach(this.hostIds, (hostId: string, index: number) => {
              Column() {
                if (index > 0) this.rowDivider()
                Row({ space: 10 }) {
                  Stack() {
                    Circle().width(34).height(34).fill($r('app.color.metric_chip_bg'))
                    SymbolGlyph($r('sys.symbol.wifi'))
                      .fontSize(15)
                      .fontColor([$r('sys.color.ohos_id_color_text_primary')])
                  }
                  Column({ space: 2 }) {
                    Text($r('app.string.pc_label', hostId.slice(0, 4)))
                      .fontSize(15)
                      .fontWeight(FontWeight.Medium)
                      .fontColor($r('sys.color.ohos_id_color_text_primary'))
                    Text(this.hostState(hostId))
                      .fontSize(12)
                      .fontColor($r('sys.color.ohos_id_color_text_secondary'))
                  }
                  .alignItems(HorizontalAlign.Start)
                  .layoutWeight(1)
                  Button($r('app.string.forget'))
                    .buttonStyle(ButtonStyleMode.NORMAL)
                    .fontColor($r('app.color.status_error'))
                    .fontSize(13)
                    .height(36)
                    .onClick(() => this.confirmForget(hostId))
                }
                .width('100%')
                .height(60)
                .padding({ left: 14, right: 14 })
              }
            }, (hostId: string) => hostId)
          }
          .borderRadius(CARD_RADIUS)
          .backgroundColor($r('sys.color.comp_background_list_card'))
        }
      }.width('100%').padding({ left: 16, right: 16, bottom: 20 })
    }.width('100%').scrollBar(BarState.Off)
  }

  @Builder
  rootPage() {
    Scroll() {
      Column({ space: 10 }) {
        this.sectionTitle($r('app.string.section_aod'))
        Column() {
          Row({ space: 12 }) {
            Text($r('app.string.aod_auto'))
              .fontSize(15)
              .fontColor($r('sys.color.ohos_id_color_text_primary'))
              .layoutWeight(1)
            Toggle({ type: ToggleType.Switch, isOn: this.settings.enabled })
              .accessibilityText($r('app.string.aod_auto'))
              .onChange((value: boolean) => { this.settings.enabled = value; this.save(); })
          }
          .width('100%')
          .height(54)
          .padding({ left: 16, right: 16 })
          this.rowDivider()
          this.entryRow($r('app.string.aod_options'), `${metricCount(this.settings)}/${MAX_METRICS}`,
            () => { this.navigateTo(SettingsPage.Aod); })
        }
        .borderRadius(CARD_RADIUS)
        .backgroundColor($r('sys.color.comp_background_list_card'))

        this.sectionTitle($r('app.string.section_devices'))
        Column() {
          this.entryRow($r('app.string.paired_pcs'),
            this.unavailable ? '' : (this.hostIds.length > 0 ? $r('app.string.paired_count', this.hostIds.length) : $r('app.string.no_paired_pcs')),
            () => { this.load(); this.navigateTo(SettingsPage.Paired); })
        }
        .borderRadius(CARD_RADIUS)
        .backgroundColor($r('sys.color.comp_background_list_card'))

        Button() {
          Row({ space: 8 }) {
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
        .width('100%')
        .height(46)
        .margin({ top: 6 })
        .onClick(() => this.openAod())
      }
      .width('100%')
      .alignItems(HorizontalAlign.Start)
      .padding({ left: 16, right: 16, bottom: 20 })
    }
    .width('100%')
    .scrollBar(BarState.Off)
  }

  build() {
    Column() {
      Row({ space: 10 }) {
        if (this.page !== SettingsPage.Root) {
          Button({ type: ButtonType.Circle }) {
            SymbolGlyph($r('sys.symbol.chevron_backward'))
              .fontSize(18).fontColor([$r('sys.color.ohos_id_color_text_primary')])
          }
          .width(40).height(40).buttonStyle(ButtonStyleMode.NORMAL)
          .accessibilityText($r('app.string.settings_back'))
          .onClick(() => { this.navigateTo(SettingsPage.Root); })
        }
        Text(this.page === SettingsPage.Root ? $r('app.string.settings') :
          this.page === SettingsPage.Aod ? $r('app.string.aod_options') : $r('app.string.paired_pcs'))
          .fontSize(20).fontWeight(FontWeight.Bold).layoutWeight(1)
          .fontColor($r('sys.color.ohos_id_color_text_primary'))
        Button({ type: ButtonType.Circle }) {
          SymbolGlyph($r('sys.symbol.xmark'))
            .fontSize(18).fontColor([$r('sys.color.ohos_id_color_text_primary')])
        }
        .width(40).height(40).buttonStyle(ButtonStyleMode.NORMAL)
        .accessibilityText($r('app.string.settings_close'))
        .onClick(() => this.close())
      }
      .width('100%').height(58).padding({ left: 16, right: 16 })

      if (this.page === SettingsPage.Aod) {
        Column() { this.options() }
          .width('100%')
          .layoutWeight(1)
          .transition(TransitionEffect.OPACITY.animation({ duration: 220, curve: Curve.FastOutSlowIn })
            .combine(TransitionEffect.translate({ x: 24 })))
      } else if (this.page === SettingsPage.Paired) {
        Column() { this.pairedPcs() }
          .width('100%')
          .transition(TransitionEffect.OPACITY.animation({ duration: 220, curve: Curve.FastOutSlowIn })
            .combine(TransitionEffect.translate({ x: 24 })))
      } else {
        Column() { this.rootPage() }
          .width('100%')
          .transition(TransitionEffect.OPACITY.animation({ duration: 200, curve: Curve.FastOutSlowIn })
            .combine(TransitionEffect.translate({ x: -16 })))
      }
    }
    .width('100%')
    .constraintSize({ maxWidth: 720, maxHeight: this.maxHeight })
    .backgroundColor(SHEET_BACKGROUND)
  }
}
