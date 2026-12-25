import { strings } from "../strings";
import { Modal } from "./Modal";

export function ConfirmDialog({ title, body, hint, confirmLabel, busyLabel = strings.confirmDialog.switching, busy, onConfirm, onCancel }: { title: string; body: string; hint?: string; confirmLabel: string; busyLabel?: string; busy: boolean; onConfirm: () => void; onCancel: () => void }) {
  return <Modal title={title} canClose={!busy} onClose={() => { if (!busy) onCancel(); }} className="confirm-dialog"><p>{body}</p>{hint && <p className="confirm-dialog-hint">{hint}</p>}<div className="dialog-actions"><button className="dialog-secondary" onClick={onCancel} disabled={busy}>{strings.confirmDialog.cancel}</button><button className="primary-button" onClick={onConfirm} disabled={busy}>{busy ? busyLabel : confirmLabel}</button></div></Modal>;
}
