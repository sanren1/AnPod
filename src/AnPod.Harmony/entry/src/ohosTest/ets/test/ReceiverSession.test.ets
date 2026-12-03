import { describe, expect, it } from '@ohos/hypium';
import { resumesWireless } from '../../../main/ets/model/ReceiverSession';

export default function receiverSessionTest() {
  describe('ReceiverSession', () => {
    it('wired_run_end_resumes_wireless_only_when_saved_and_not_closing', 0, () => {
      expect(resumesWireless('stopped', true, false)).assertTrue();
      expect(resumesWireless('failed', true, false)).assertTrue();
      expect(resumesWireless('stopped', false, false)).assertFalse();
      expect(resumesWireless('stopped', true, true)).assertFalse();
      expect(resumesWireless('connected', true, false)).assertFalse();
      expect(resumesWireless(undefined, true, false)).assertFalse();
    });
  });
}
