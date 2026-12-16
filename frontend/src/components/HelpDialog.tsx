import { strings } from "../strings";
import type { Snapshot } from "../appTypes";
import { Modal } from "./Modal";

export function HelpDialog({ transport, onClose, returnFocusTarget }: { transport: Snapshot["connectionTransport"]; onClose: () => void; returnFocusTarget?: () => HTMLElement | null }) {
  return <Modal title={strings.helpDialog.title} onClose={onClose} className="help-dialog" returnFocusTarget={returnFocusTarget}>
    {transport === "usb" ? <><h3>{strings.helpDialog.usbTitle}</h3><ol><li>{strings.helpDialog.usbStep1}</li><li>{strings.helpDialog.usbStep2}</li></ol></>
      : <><h3>{strings.helpDialog.udpTitle}</h3><ol><li>{strings.helpDialog.udpStep1}</li><li>{strings.helpDialog.udpStep2}</li><li>{strings.helpDialog.udpStep3}</li></ol></>}
    <p>{transport === "usb" ? strings.helpDialog.usbPlaybackNote : strings.helpDialog.receiverRestartNote}</p><button className="dialog-secondary" onClick={onClose}>{strings.helpDialog.finish}</button>
  </Modal>;
}
