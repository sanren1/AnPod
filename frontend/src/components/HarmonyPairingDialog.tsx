import { strings } from "../strings";
import { ConfirmDialog } from "./ConfirmDialog";

// Shows the six-digit code and a short confirmation guide; the tablet shows the same code and asks again.
export function HarmonyPairingDialog({ code, busy, onAnswer }: { code: string; busy: boolean; onAnswer: (accept: boolean) => void }) {
  return <ConfirmDialog title={strings.harmonyPairing.title} body={code} hint={strings.harmonyPairing.guide} confirmLabel={strings.harmonyPairing.confirm} busyLabel={strings.harmonyPairing.confirm} busy={busy} onConfirm={() => onAnswer(true)} onCancel={() => onAnswer(false)} />;
}
