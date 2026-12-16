import { useEffect, useRef, type Ref, type ReactNode } from "react";
import { X } from "lucide-react";
import { strings } from "../strings";

export function Modal({ title, children, onClose, className = "", canClose = true, returnFocusTarget }: { title: string; children: ReactNode; onClose: () => void; className?: string; canClose?: boolean; returnFocusTarget?: () => HTMLElement | null }) {
  const ref = useRef<HTMLDialogElement>(null);
  const titleRef = useRef<HTMLHeadingElement>(null);
  const onCloseRef = useRef(onClose);
  const canCloseRef = useRef(canClose);
  useEffect(() => {
    onCloseRef.current = onClose;
    canCloseRef.current = canClose;
  });
  useEffect(() => {
    const dialog = ref.current;
    if (!dialog) return;
    const opener = document.activeElement instanceof HTMLElement ? document.activeElement : null;
    if (!dialog.open) dialog.showModal();
    titleRef.current?.focus({ preventScroll: true });
    const key = (event: KeyboardEvent) => { if (event.key === "Escape") { event.preventDefault(); if (canCloseRef.current) onCloseRef.current(); } };
    dialog.addEventListener("keydown", key);
    return () => {
      dialog.removeEventListener("keydown", key);
      if (dialog.open) dialog.close();
      const replacementModal = [...document.querySelectorAll("dialog.modal")].some(candidate => candidate !== dialog);
      const focusTarget = returnFocusTarget?.() ?? opener;
      if (!replacementModal && focusTarget?.isConnected) focusTarget.focus({ preventScroll: true });
    };
  }, []);
  return <dialog ref={ref} aria-label={title} className={`modal ${className}`} onCancel={event => { event.preventDefault(); if (canClose) onClose(); }} onClick={event => { const dialog = ref.current; if (!canClose || !dialog || event.target !== dialog) return; const rect = dialog.getBoundingClientRect(); if (event.clientX < rect.left || event.clientX > rect.right || event.clientY < rect.top || event.clientY > rect.bottom) onClose(); }}>
    <div className="modal-head"><h2 ref={titleRef} tabIndex={-1}>{title}</h2><button className="icon-button" disabled={!canClose} onClick={() => { if (canClose) onClose(); }} aria-label={strings.modal.close}><X size={18} /></button></div>{children}
  </dialog>;
}


export function ErrorDetails({ className = "", id, summary, details, summaryRef }: { className?: string; id?: string; summary: string; details: string; summaryRef?: Ref<HTMLParagraphElement> }) {
  return <div id={id} className={`inline-error error-details ${className}`} role="alert">
    <p ref={summaryRef} tabIndex={-1}>{summary}</p>
    <details><summary>{strings.app.showTechnicalDetails}</summary><pre>{details}</pre></details>
  </div>;
}
