import { useEffect, useRef, useState } from "react";
import type { RefObject } from "react";
import { listen } from "@tauri-apps/api/event";
import { adbTarget, harmonyStandardBlocked, preflight, preflightMessage } from "../preflight";
import { invokeApp, isDesktop, requiresSetup } from "../appRuntime";
import { strings } from "../strings";
import type { Device, Snapshot, Panel, ReceiverInstallProgress } from "../appTypes";
import type { useNetworkWizard } from "./useNetworkWizard";
import type { useReceiverInstall } from "./useReceiverInstall";

/** Main button and direct connect/disconnect actions, including the cancellable connection start. */
export function useMainAction({ active, apply, cancelNetworkStart, cancelOperationLockRef, cleanupPending, dismissNotice, mainListenerGenerationRef, mainListenerPending, networkStartPending, notify, offerListenerChoice, openAoaDialog, openNetworkDialog, pairedPhoneCount, chooseFirst, checks, panelRef, preferredWirelessBinding, refreshBindings, setReceiverManagerSerial, receiverOperationBusy, selected, setBackgroundStartMode, setCancelPending, setMainListenerPending, setPanel, setWorking, snapshot, startBackgroundConnection, startMainScreenWaiting, stopOfferListener, wiredMode, wirelessUdpMode, working }: {
  active: boolean;
  apply: (value: Snapshot) => void;
  cancelNetworkStart: ReturnType<typeof useNetworkWizard>["cancelNetworkStart"];
  cancelOperationLockRef: RefObject<boolean>;
  cleanupPending: boolean;
  dismissNotice: () => void;
  mainListenerGenerationRef: ReturnType<typeof useNetworkWizard>["mainListenerGenerationRef"];
  mainListenerPending: ReturnType<typeof useNetworkWizard>["mainListenerPending"];
  networkStartPending: ReturnType<typeof useNetworkWizard>["networkStartPending"];
  notify: (message: string) => void;
  offerListenerChoice: ReturnType<typeof useNetworkWizard>["offerListenerChoice"];
  openAoaDialog: (disconnectCurrent?: boolean, bypassBusy?: boolean) => Promise<void>;
  openNetworkDialog: ReturnType<typeof useNetworkWizard>["openNetworkDialog"];
  pairedPhoneCount: number | null;
  chooseFirst: boolean;
  checks: Record<string, import("../appTypes").Preflight>;
  panelRef: RefObject<Panel | null>;
  preferredWirelessBinding: string | null;
  refreshBindings: () => void;
  setReceiverManagerSerial: (serial: string) => void;
  receiverOperationBusy: ReturnType<typeof useReceiverInstall>["receiverOperationBusy"];
  selected: Device | undefined;
  setBackgroundStartMode: ReturnType<typeof useNetworkWizard>["setBackgroundStartMode"];
  setCancelPending: (value: boolean) => void;
  setMainListenerPending: ReturnType<typeof useNetworkWizard>["setMainListenerPending"];
  setPanel: (panel: Panel | null) => void;
  setWorking: (value: boolean) => void;
  snapshot: Snapshot | null;
  startBackgroundConnection: ReturnType<typeof useNetworkWizard>["startBackgroundConnection"];
  startMainScreenWaiting: ReturnType<typeof useNetworkWizard>["startMainScreenWaiting"];
  stopOfferListener: ReturnType<typeof useNetworkWizard>["stopOfferListener"];
  wiredMode: Snapshot["settings"]["wiredMode"];
  wirelessUdpMode: boolean;
  working: boolean;
}) {
  const cancellableConnectionStart = useRef(false);
  const connectionStartGeneration = useRef(0);
  const [setupStageLabel, setSetupStageLabel] = useState("");
  const installProgressUnlisten = useRef<(() => void) | null>(null);
  useEffect(() => () => {
    installProgressUnlisten.current?.();
    installProgressUnlisten.current = null;
  }, []);
  const beginStart = () => {
    cancellableConnectionStart.current = true;
    setWorking(true);
    return ++connectionStartGeneration.current;
  };
  const finishStart = (generation: number) => {
    if (generation !== connectionStartGeneration.current) return;
    cancellableConnectionStart.current = false;
    setSetupStageLabel("");
    setWorking(false);
  };
  const cancelPendingConnection = async () => {
    if (cancelOperationLockRef.current) return;
    cancelOperationLockRef.current = true;
    setCancelPending(true);
    try {
      const cancelled = await invokeApp<Snapshot>("cancel_operation");
      connectionStartGeneration.current++;
      cancellableConnectionStart.current = false;
      setSetupStageLabel("");
      setWorking(false);
      apply(cancelled);
    } finally { cancelOperationLockRef.current = false; setCancelPending(false); }
  };
  const setOutput = async (output: "computer" | "phone") => {
    if (!snapshot) return;
    if (working || snapshot.busy || cleanupPending || receiverOperationBusy) return;
    if (output === "phone" && snapshot.state === "managementOnly") return;
    if (output === "phone" && !active && wirelessUdpMode) {
      openNetworkDialog(); return;
    }
    if (output === "phone" && !active && !selected) {
      setPanel("help");
      return;
    }
    if (output === "phone" && !active && selected) return connect("connect_device");
    setWorking(true);
    try { apply(await invokeApp<Snapshot>("set_output", { output })); }
    catch (error) { notify(String(error)); }
    finally { setWorking(false); }
  };

  const disconnect = async () => {
    setWorking(true);
    try {
      const listenerStopped = offerListenerChoice.current ? await stopOfferListener() : true;
      const result = await invokeApp<{ success: boolean; message: string; snapshot: Snapshot }>("disconnect");
      apply(result.snapshot);
      if (result.success && listenerStopped) dismissNotice(); else if (!result.success) notify(result.message);
    } catch (error) { notify(String(error)); }
    finally { setWorking(false); }
  };

  const direct = snapshot?.connectionTransport === "usb" && wiredMode === "aoa";
  const usb = snapshot?.connectionTransport === "usb" && selected && selected.transport !== "wifi" && selected.platform !== "harmony" ? selected : undefined;
  const needsFirstSetup = !active && !cleanupPending && !chooseFirst && (usb?.connectable
    ? requiresSetup(checks[usb.serial]?.status, pairedPhoneCount)
    : !selected && pairedPhoneCount === 0);
  const setup = (serial = "") => {
    setBackgroundStartMode(false);
    setReceiverManagerSerial(serial);
    setPanel("setup");
  };
  const openDirect = () => {
    if (chooseFirst) setPanel("device");
    else if (usb) void connect("aoa");
    else if (needsFirstSetup) setup();
    else void openAoaDialog();
  };
  const runMainAction = () => {
    if (!snapshot) return;
    if (networkStartPending) {
      void cancelNetworkStart();
    } else if (cancellableConnectionStart.current || snapshot.state === "connecting" || snapshot.state === "reconnecting") {
      void cancelPendingConnection().catch(error => notify(String(error)));
    } else if (snapshot.wirelessConnectionOffers.active || mainListenerPending) {
      mainListenerGenerationRef.current++;
      setMainListenerPending(false);
      void stopOfferListener();
    } else if (cleanupPending || (active && (snapshot.state === "managementOnly" || snapshot.output === "phone"))) {
      void disconnect();
    } else if (!active && direct) {
      openDirect();
    } else if (!active && chooseFirst && !wirelessUdpMode) {
      setPanel("device");
    } else if (needsFirstSetup && !usb) {
      setup();
    } else if (!active && wirelessUdpMode) {
      if (preferredWirelessBinding) void startBackgroundConnection(preferredWirelessBinding);
      else void startMainScreenWaiting();
    } else if (active || selected) {
      void setOutput("phone");
    } else {
      setPanel("help");
    }
  };

  const currentSerial = useRef(selected?.serial);
  useEffect(() => { currentSerial.current = selected?.serial; }, [selected?.serial]);
  const connect = async (command: "connect_device_only" | "connect_device" | "aoa") => {
    if (!snapshot) return;
    if (wirelessUdpMode) {
      openNetworkDialog(); return;
    }
    if (!selected) return;
    if (harmonyStandardBlocked(selected, snapshot.settings.audioQuality)) {
      notify(strings.app.harmonyStandardUnsupported);
      return;
    }
    const panel = panelRef.current;
    const generation = beginStart();
    try {
      let check = await preflight(adbTarget(selected));
      if (connectionStartGeneration.current !== generation || cancelOperationLockRef.current
        || panelRef.current !== panel || currentSerial.current !== selected.serial) return;
      if (usb && check.status === "install") {
        const operationId = `${Date.now()}-${Math.random().toString(36).slice(2)}`;
        setSetupStageLabel(strings.app.mainSetupInstalling);
        let stopListening: (() => void) | null = null;
        if (isDesktop) {
          try {
            stopListening = await listen<ReceiverInstallProgress>("anpod://receiver-install-progress", event => {
              const payload = event.payload;
              if (payload.operationId !== operationId || payload.serial !== selected.serial) return;
              if (connectionStartGeneration.current !== generation) return;
              if (payload.stage === "checking") setSetupStageLabel(strings.app.mainSetupChecking);
              else if (payload.stage === "transferring") setSetupStageLabel(strings.app.mainSetupInstalling);
              else if (payload.stage === "verifying") setSetupStageLabel(strings.app.mainSetupVerifying);
            });
            installProgressUnlisten.current = stopListening;
          } catch {
            stopListening = null;
          }
        }
        try {
          await invokeApp("receiver_install", { serial: selected.serial, operationId });
        } finally {
          stopListening?.();
          if (installProgressUnlisten.current === stopListening) installProgressUnlisten.current = null;
        }
        if (connectionStartGeneration.current !== generation || cancelOperationLockRef.current) return;
        check = await preflight(adbTarget(selected));
      }
      if (usb && check.status === "pair") {
        setSetupStageLabel(strings.app.mainSetupPairing);
        await invokeApp<string>("pair_usb_receiver", { serial: selected.serial });
        refreshBindings();
        if (connectionStartGeneration.current !== generation || cancelOperationLockRef.current) return;
        check = await preflight(adbTarget(selected));
      }
      if (connectionStartGeneration.current !== generation || cancelOperationLockRef.current
        || panelRef.current !== panel || currentSerial.current !== selected.serial) return;
      if (requiresSetup(check.status, null)) return setup(usb?.serial);
      if (check.status === "upgrade") {
        setReceiverManagerSerial(usb?.serial ?? "");
        setPanel("receiver");
        return;
      }
      if (check.status !== "ready") {
        notify(preflightMessage(check));
        return;
      }
      if (command === "aoa") {
        cancellableConnectionStart.current = false;
        return await openAoaDialog(false, true);
      }
      setSetupStageLabel(strings.app.connecting);
      const result = await invokeApp<{ success: boolean; message: string; snapshot: Snapshot }>(command, { serial: selected.serial });
      if (connectionStartGeneration.current !== generation) return;
      apply(result.snapshot);
      if (!result.success) notify(result.message);
    } catch (error) { if (connectionStartGeneration.current === generation) notify(String(error)); }
    finally { finishStart(generation); }
  };

  return { beginStart, finishStart, cancelPendingConnection, cancellableConnectionStart, connectOnly: () => connect("connect_device_only"), openDirect, connectionStartGeneration, needsFirstSetup, runMainAction, setOutput, setupStageLabel };
}
