import { useEffect, useEffectEvent, useLayoutEffect, useMemo, useRef, useState } from "react";
import { LoaderCircle, Search } from "lucide-react";
import { createDialogOfferListener } from "../dialogOfferListener";
import { strings } from "../strings";
import type { Device, Snapshot, PrivateIpv4Interface, ReceiverIpv4Interface, ReceiverStatus, NetworkCandidate, ReceiverPackageCandidate, BindingResetPreview, BindingResetResult, ReceiverUsbOperation, ReceiverUsbOperationResult, ReceiverInstallProgress, HostDiscoverySnapshot, NetworkStartRequest, BackgroundTrustTarget, BackgroundTrustStatus } from "../appTypes";
import { invokeApp, errorDetail, harmonyBindingReferences, hasActiveSession, bindingLabel, bindingChoiceLabels, offerBindingFor, offerRowFor, bindingReferenceLabel, backgroundTrustKindLabel, backgroundTrustPersistenceLabel, backgroundTrustRemaining, needsReceiverUpdate, receiverErrorMessage, wirelessDiscoverySummary, isIpv4Endpoint, sameIpv4Subnet, bootstrapNetworkPairs, endpointFitsInterface } from "../appRuntime";
import { Modal } from "./Modal";
import { ErrorDetails } from "./Modal";
import { BindingReferenceList } from "./BindingReferenceList";
import { SavedDeviceRow } from "./SavedDeviceRow";
import type { DeviceRowError } from "./SavedDeviceRow";
import { NetworkSetupWizard } from "./NetworkSetupWizard";
import { ReceiverAppManager } from "./ReceiverAppManager";
import { ConfirmDialog } from "./ConfirmDialog";

export function NetworkReceiverDialog({ snapshot, backgroundStartMode, backgroundChoicePrefill, networkRecoveryMode, onConnect, preferredBindingReference, setupWizard, usbDevices, usbSeenDevices, receiverManagerOnly, initialReceiverSerial, requiredChoices, disabled, receiverOperationBusy, receiverOperationResult, receiverOperationProgress, audioSessionActive, bindingProfiles, offers, error, onError, onStart, onSetOfferListener, onAcceptOffer, onReceiverSerialChange, onRefreshDevices, onReceiverOperation, onAddDevice, onPaired, onRestoreOfferListener, onOpenReceiverManager, onClose }: {
  snapshot: Snapshot;
  backgroundStartMode: boolean; backgroundChoicePrefill: { localAddress: string; bindingReference: string };
  networkRecoveryMode: boolean; onConnect: (bindingReference?: string, localAddress?: string) => void; preferredBindingReference: string;
  setupWizard: boolean;
  receiverManagerOnly: boolean;
  initialReceiverSerial: string;
  requiredChoices: { interfaceAddress: boolean; bindingReference: boolean };
  usbDevices: Device[]; usbSeenDevices: Device[]; disabled: boolean; receiverOperationBusy: boolean; receiverOperationResult: ReceiverUsbOperationResult | null; receiverOperationProgress: ReceiverInstallProgress | null; audioSessionActive: boolean; bindingProfiles: Record<string, { platform?: string }>; offers: HostDiscoverySnapshot; error: string; onError: (error: string) => void;
  onStart: (request: NetworkStartRequest) => void; onSetOfferListener: (localAddress: string, allowed: boolean, bindingReference?: string, silent?: boolean) => Promise<boolean>;
  onAcceptOffer: (offerId: string, bindingReference: string) => void; onReceiverSerialChange: (serial: string) => void;
  onRefreshDevices: () => void; onReceiverOperation: (operation: ReceiverUsbOperation) => void; onAddDevice: () => void; onPaired?: (bindingReference: string) => void; onRestoreOfferListener: () => void; onOpenReceiverManager: () => void; onClose: () => void;
}) {
  const [method, setMethod] = useState<"bootstrap" | "paired">(backgroundStartMode ? "paired" : "bootstrap");
  const [setupStep, setSetupStep] = useState<1 | 2>(1);
  const [offerBindings, setOfferBindings] = useState<Record<string, string>>({});
  const [interfaces, setInterfaces] = useState<PrivateIpv4Interface[]>([]);
  const [receiverInterfaces, setReceiverInterfaces] = useState<ReceiverIpv4Interface[]>([]);
  const [bindings, setBindings] = useState<string[]>([]);
  const [candidates, setCandidates] = useState<NetworkCandidate[]>([]);
  const [localAddress, setLocalAddress] = useState(backgroundStartMode ? backgroundChoicePrefill.localAddress : "");
  const [serial, setSerial] = useState("");
  const [receiverAddress, setReceiverAddress] = useState("");
  const [bindingReference, setBindingReference] = useState(backgroundStartMode && backgroundChoicePrefill.bindingReference
    ? backgroundChoicePrefill.bindingReference : preferredBindingReference);
  const [selectedOfferId, setSelectedOfferId] = useState("");
  const [peer, setPeer] = useState("");
  const [loading, setLoading] = useState(false);
  const [receiverAction, setReceiverAction] = useState<"checking" | null>(null);
  const [receiverStatus, setReceiverStatus] = useState<ReceiverStatus | null>(null);
  const [receiverError, setReceiverError] = useState("");
  const [updateCandidate, setUpdateCandidate] = useState<ReceiverPackageCandidate | null>(null);
  const [updateCandidateError, setUpdateCandidateError] = useState("");
  const udpMode = snapshot.connectionTransport === "wireless";
  const [candidateLoading, setCandidateLoading] = useState(false);
  const [localError, setLocalError] = useState("");
  // Waiting for a phone that taps "连接电脑" starts while the dialog is open and is undone on close.
  const listenerCall = useRef(onSetOfferListener);
  listenerCall.current = onSetOfferListener;
  const restoreListener = useEffectEvent(onRestoreOfferListener);
  const [offerListener] = useState(createDialogOfferListener);
  const [bindingsLoaded, setBindingsLoaded] = useState(false);
  const [rowTarget, setRowTarget] = useState<{ reference: string; key: string | null }>(() => ({
    reference: backgroundChoicePrefill.bindingReference,
    key: backgroundChoicePrefill.bindingReference ? null : "",
  }));
  const autoAcceptedOfferIds = useRef(new Set<string>());
  const [dismissedOffers, setDismissedOffers] = useState<string[]>([]);
  const [moreOpen, setMoreOpen] = useState(networkRecoveryMode && (requiredChoices.interfaceAddress || requiredChoices.bindingReference));
  const [addressNotice, setAddressNotice] = useState("");
  const [bindingResetPreview, setBindingResetPreview] = useState<BindingResetPreview | null>(null);
  const [bindingResetResult, setBindingResetResult] = useState<BindingResetResult | null>(null);
  const [bindingResetError, setBindingResetError] = useState("");
  const [bindingResetLoading, setBindingResetLoading] = useState(false);
  const [bindingResetBusy, setBindingResetBusy] = useState(false);
  const [backgroundTrust, setBackgroundTrust] = useState<{ value: BackgroundTrustStatus; checkedAt: number; targetKey: string } | null>(null);
  const [backgroundTrustError, setBackgroundTrustError] = useState("");
  const [backgroundTrustNotice, setBackgroundTrustNotice] = useState("");
  const [backgroundTrustBusy, setBackgroundTrustBusy] = useState(false);
  const [confirmBackgroundTrustRevoke, setConfirmBackgroundTrustRevoke] = useState(false);
  const alertRef = useRef<HTMLParagraphElement>(null);
  const setupStepRef = useRef<HTMLDivElement>(null);
  const receiverGeneration = useRef(0);
  const receiverCheckInFlight = useRef<{ serial: string; generation: number; promise: Promise<ReceiverStatus | null> } | null>(null);
  const serialRef = useRef(serial);
  serialRef.current = serial;
  const discoveryGeneration = useRef(0);
  const networkInfoGeneration = useRef(0);
  const bindingResetGeneration = useRef(0);
  const backgroundTrustGeneration = useRef(0);
  const backgroundTrustTargetKeyRef = useRef("");
  const pendingBackgroundRevokeTargetRef = useRef<{ key: string; target: BackgroundTrustTarget } | null>(null);
  const snapshotRef = useRef(snapshot);
  const backgroundChoiceInvalidated = useRef({ interfaceAddress: false, bindingReference: false });
  snapshotRef.current = snapshot;
  const methodManuallySelected = useRef(receiverManagerOnly || setupWizard);
  const peerManuallyEdited = useRef(false);
  const peerSelectionSource = useRef<"candidate" | "manual" | null>(null);
  const [forgetTablet, setForgetTablet] = useState<string | null>(null);
  const [forgetTabletBusy, setForgetTabletBusy] = useState(false);
  const tabletBindings = harmonyBindingReferences(bindingProfiles).filter(reference => bindings.includes(reference));
  const busy = disabled || loading || receiverAction !== null || receiverOperationBusy || candidateLoading || bindingResetLoading || bindingResetBusy || backgroundTrustBusy || forgetTabletBusy;
  const selectedOffer = offers.offers.find(offer => offer.id === selectedOfferId) ?? (offers.offers.length === 1 ? offers.offers[0] : null);
  const receiverProgressStage = receiverOperationProgress?.serial === serial ? receiverOperationProgress.stage : null;
  const receiverProgressLabel = receiverProgressStage === "checking" ? strings.network.receiverProgressChecking
    : receiverProgressStage === "transferring" ? strings.network.receiverProgressTransferring
      : receiverProgressStage === "verifying" ? strings.network.receiverProgressVerifying
        : receiverProgressStage === "completed" ? strings.network.receiverProgressCompleted
          : receiverProgressStage === "failed" ? strings.network.receiverProgressFailed : "";
  const receiverDeviceKey = usbDevices.map(device => device.serial).join("\u0000");
  const validBootstrapPairs = useMemo(() => bootstrapNetworkPairs(interfaces, receiverInterfaces), [interfaces, receiverInterfaces]);
  const compatibleReceiverInterfaces = useMemo(() => localAddress
    ? receiverInterfaces.filter(receiver => {
      const local = interfaces.find(value => value.address === localAddress);
      return !!local && sameIpv4Subnet(local.address, local.prefixLength, receiver.address, receiver.prefixLength);
    }) : [], [interfaces, localAddress, receiverInterfaces]);
  const selectedBootstrapPair = validBootstrapPairs.find(pair => pair.local.address === localAddress && pair.receiver.address === receiverAddress);

  useEffect(() => {
    if (error || localError || receiverError) alertRef.current?.focus();
  }, [error, localError, receiverError]);
  useLayoutEffect(() => {
    if (setupWizard) setupStepRef.current?.querySelector<HTMLElement>("select, button:not(:disabled), input")?.focus();
  }, [setupStep, setupWizard]);

  useEffect(() => {
    setSelectedOfferId(current => offers.offers.some(offer => offer.id === current)
      ? current : offers.offers.length === 1 ? offers.offers[0].id : "");
  }, [offers.offers]);

  const loadNetworkInfo = async () => {
    const generation = ++networkInfoGeneration.current;
    setLoading(true); setLocalError("");
    const [interfacesResult, bindingsResult] = await Promise.allSettled([
      receiverManagerOnly ? Promise.resolve([] as PrivateIpv4Interface[]) : invokeApp<PrivateIpv4Interface[]>("network_interfaces"),
      invokeApp<string[]>("receiver_binding_references"),
    ]);
    if (networkInfoGeneration.current !== generation) return;
    const errors: string[] = [];
    if (receiverManagerOnly) {
      setInterfaces([]); setLocalAddress("");
    } else if (interfacesResult.status === "fulfilled") {
      setInterfaces(interfacesResult.value);
      setLocalAddress(current => {
        if (interfacesResult.value.some(value => value.address === current)) return current;
        if (backgroundStartMode && current) { backgroundChoiceInvalidated.current.interfaceAddress = true; return ""; }
        if (backgroundStartMode && backgroundChoiceInvalidated.current.interfaceAddress) return "";
        if (backgroundStartMode && backgroundChoicePrefill.localAddress) {
          if (interfacesResult.value.some(value => value.address === backgroundChoicePrefill.localAddress)) return backgroundChoicePrefill.localAddress;
          backgroundChoiceInvalidated.current.interfaceAddress = true; return "";
        }
        if (!requiredChoices.interfaceAddress && interfacesResult.value.some(value => value.address === offers.interfaceAddress)) {
          return offers.interfaceAddress ?? "";
        }
        if (!requiredChoices.interfaceAddress && interfacesResult.value.length > 0) {
          const onlineAddress = (snapshot.presence ?? []).find(entry => entry.online && entry.lastAddress)?.lastAddress;
          const matching = onlineAddress
            ? interfacesResult.value.find(iface => sameIpv4Subnet(iface.address, iface.prefixLength, onlineAddress, iface.prefixLength))
            : undefined;
          return matching?.address ?? interfacesResult.value[0].address;
        }
        return "";
      });
      if (interfacesResult.value.length === 0) errors.push(strings.network.unavailableComputerInterface);
    } else errors.push(String(interfacesResult.reason));
    if (bindingsResult.status === "fulfilled") {
      const values = bindingsResult.value;
      setBindings(values); setBindingsLoaded(true);
      setBindingReference(current => {
        if (values.includes(current)) return current;
        if (backgroundStartMode && current) { backgroundChoiceInvalidated.current.bindingReference = true; return ""; }
        if (backgroundStartMode && backgroundChoiceInvalidated.current.bindingReference) return "";
        if (backgroundStartMode && backgroundChoicePrefill.bindingReference) {
          if (values.includes(backgroundChoicePrefill.bindingReference)) return backgroundChoicePrefill.bindingReference;
          backgroundChoiceInvalidated.current.bindingReference = true; return "";
        }
        return receiverManagerOnly && snapshot.sessionTransport === "lan" && snapshot.sessionReceiverBinding && values.includes(snapshot.sessionReceiverBinding)
          ? snapshot.sessionReceiverBinding
          : !receiverManagerOnly && !requiredChoices.bindingReference && values.length === 1 ? values[0] : "";
      });
      if (!methodManuallySelected.current) setMethod(backgroundStartMode ? "paired" : values.length > 0 ? "paired" : "bootstrap");
    } else errors.push(String(bindingsResult.reason));
    setLocalError(errors.join("；"));
    if (networkInfoGeneration.current === generation) setLoading(false);
  };
  const confirmForgetTablet = async () => {
    if (!forgetTablet) return;
    setForgetTabletBusy(true);
    const failure = await invokeApp("forget_harmony_binding", { reference: forgetTablet }).then(() => "", reason => String(reason));
    setForgetTabletBusy(false); setForgetTablet(null);
    if (failure) setLocalError(failure);
    else await loadNetworkInfo();
  };
  const invalidateBindingReset = () => {
    bindingResetGeneration.current++;
    setBindingResetPreview(null); setBindingResetResult(null); setBindingResetError("");
    setBindingResetLoading(false); setBindingResetBusy(false);
  };
  const previewBindingReset = async (deviceSerial: string, recheck = false) => {
    const generation = ++bindingResetGeneration.current;
    const isCurrent = () => generation === bindingResetGeneration.current && serialRef.current === deviceSerial;
    setBindingResetPreview(null); setBindingResetResult(null); setBindingResetError("");
    setBindingResetLoading(true);
    const independentRefresh = recheck
      ? Promise.all([loadNetworkInfo(), Promise.resolve(onRefreshDevices())])
      : null;
    try {
      if (recheck) {
        const status = await checkReceiver(deviceSerial);
        if (!isCurrent()) return;
        if (!status) throw new Error(strings.network.receiverStatusUnavailable);
      }
      if (!isCurrent()) return;
      const preview = await invokeApp<BindingResetPreview>("receiver_binding_reset_preview", { serial: deviceSerial });
      if (!isCurrent()) return;
      if (independentRefresh) {
        await independentRefresh;
        if (!isCurrent()) return;
      }
      setBindingResetPreview(preview);
    } catch (reason) {
      if (isCurrent()) setBindingResetError(String(reason));
    } finally {
      if (isCurrent()) setBindingResetLoading(false);
    }
  };
  const confirmBindingReset = async () => {
    const preview = bindingResetPreview;
    if (!preview || preview.serial !== serialRef.current || preview.receiverBusy || preview.phoneState === "pending" || preview.phoneState === "failed") return;
    const generation = ++bindingResetGeneration.current;
    setBindingResetPreview(null); setBindingResetError(""); setBindingResetBusy(true);
    try {
      const result = await invokeApp<BindingResetResult>("receiver_reset_binding", { preview });
      if (generation !== bindingResetGeneration.current || serialRef.current !== preview.serial) return;
      setBindingResetResult(result);
      await Promise.all([loadNetworkInfo(), Promise.resolve(onRefreshDevices())]);
    } catch (reason) {
      if (generation === bindingResetGeneration.current && serialRef.current === preview.serial) setBindingResetError(String(reason));
    } finally {
      if (generation === bindingResetGeneration.current && serialRef.current === preview.serial) setBindingResetBusy(false);
    }
  };
  useEffect(() => () => { bindingResetGeneration.current++; }, []);
  useEffect(() => {
    void loadNetworkInfo();
    return () => { networkInfoGeneration.current++; };
  }, [receiverManagerOnly]);
  useEffect(() => {
    let disposed = false;
    setUpdateCandidate(null); setUpdateCandidateError("");
    setCandidateLoading(true);
    void invokeApp<ReceiverPackageCandidate | null>("receiver_update_candidate")
      .then(value => {
        if (disposed) return;
        setUpdateCandidate(value);
        if (value?.bindingReference && value.bindingReference === snapshot.sessionReceiverBinding && bindings.includes(value.bindingReference))
          setBindingReference(value.bindingReference);
      })
      .catch(reason => { if (!disposed) setUpdateCandidateError(String(reason)); })
      .finally(() => { if (!disposed) setCandidateLoading(false); });
    return () => { disposed = true; };
  }, [receiverManagerOnly, snapshot.sessionReceiverBinding, snapshot.sessionCapabilities?.managementCompatible, snapshot.sessionCapabilities?.versionCode, snapshot.sessionCapabilities?.capabilityBits]);
  useEffect(() => {
    invalidateBindingReset();
    const next = usbDevices.some(device => device.serial === serial) ? serial
      : (receiverManagerOnly || setupWizard) && usbDevices.some(device => device.serial === initialReceiverSerial) ? initialReceiverSerial
        : receiverManagerOnly && usbDevices.length === 1 ? usbDevices[0].serial
        : !receiverManagerOnly && usbDevices.length === 1 ? usbDevices[0].serial : "";
    setSerial(next);
    onReceiverSerialChange(next);
  }, [receiverDeviceKey, receiverManagerOnly, setupWizard, initialReceiverSerial]);
  const readReceiverInterfaces = async (deviceSerial: string, generation: number) => {
    const values = await invokeApp<ReceiverIpv4Interface[]>("receiver_network_interfaces", { serial: deviceSerial });
    if (receiverGeneration.current !== generation || serialRef.current !== deviceSerial) return;
    setReceiverInterfaces(values);
    setReceiverAddress(current => values.some(value => value.address === current) ? current : "");
    setLocalError(values.length === 0 ? strings.network.receiverHasNoIpv4 : "");
  };
  const readReceiverStatusAndInterfaces = async (deviceSerial: string, generation: number): Promise<ReceiverStatus | null> => {
    const status = await invokeApp<ReceiverStatus>("receiver_status", { serial: deviceSerial });
    if (receiverGeneration.current !== generation || serialRef.current !== deviceSerial) return null;
    setReceiverStatus(status);
    setReceiverError("");
    if (receiverManagerOnly) {
      setReceiverInterfaces([]); setReceiverAddress(""); setLocalError("");
      return status;
    }
    if (!status.installed) {
      setReceiverInterfaces([]); setReceiverAddress(""); setLocalError("");
      return status;
    }
    await readReceiverInterfaces(deviceSerial, generation);
    return status;
  };
  const checkReceiver = (deviceSerial: string, clearFlowError = true): Promise<ReceiverStatus | null> => {
    if (receiverCheckInFlight.current) {
      const inFlight = receiverCheckInFlight.current;
      if (inFlight.serial === deviceSerial && inFlight.generation === receiverGeneration.current) return inFlight.promise;
      return inFlight.promise.then(() => serialRef.current === deviceSerial ? checkReceiver(deviceSerial, clearFlowError) : null);
    }
    const generation = ++receiverGeneration.current;
    if (clearFlowError) onError("");
    setReceiverStatus(null); setReceiverError(""); setReceiverInterfaces([]); setReceiverAddress(""); setLocalError("");
    setReceiverAction("checking");
    const promise = (async () => {
      try { return await readReceiverStatusAndInterfaces(deviceSerial, generation); }
      catch (reason) {
        if (receiverGeneration.current === generation && serialRef.current === deviceSerial) setReceiverError(String(reason));
        return null;
      }
      finally {
        if (receiverCheckInFlight.current?.generation === generation) receiverCheckInFlight.current = null;
        if (receiverGeneration.current === generation && serialRef.current === deviceSerial) setReceiverAction(null);
      }
    })();
    receiverCheckInFlight.current = { serial: deviceSerial, generation, promise };
    return promise;
  };
  useEffect(() => {
    if (receiverOperationBusy) { setReceiverAction(null); return; }
    if (receiverOperationResult?.serial === serial) {
      const generation = ++receiverGeneration.current;
      setReceiverStatus(receiverOperationResult.status);
      setReceiverError("");
      if (receiverManagerOnly || !receiverOperationResult.status.installed) {
        setReceiverInterfaces([]); setReceiverAddress(""); setLocalError(""); setReceiverAction(null);
        return;
      }
      setReceiverAction("checking");
      void readReceiverInterfaces(serial, generation).catch(reason => {
        if (receiverGeneration.current === generation && serialRef.current === serial) setReceiverError(String(reason));
      }).finally(() => {
        if (receiverGeneration.current === generation && serialRef.current === serial) setReceiverAction(null);
      });
      return;
    }
    setReceiverInterfaces([]); setReceiverAddress("");
    setReceiverStatus(null); setReceiverError(""); setLocalError("");
    if (serial) void checkReceiver(serial, false);
    else setReceiverAction(null);
    return () => { receiverGeneration.current++; };
  }, [receiverManagerOnly, receiverOperationBusy, receiverOperationResult, serial]);

  useEffect(() => {
    if (receiverManagerOnly) return;
    if (method === "paired") {
      if (!interfaces.some(value => value.address === localAddress)) {
        const onlineAddress = (snapshot.presence ?? []).find(entry => entry.online && entry.lastAddress)?.lastAddress;
        const matching = onlineAddress
          ? interfaces.find(iface => sameIpv4Subnet(iface.address, iface.prefixLength, onlineAddress, iface.prefixLength))
          : undefined;
        setLocalAddress(backgroundStartMode && backgroundChoiceInvalidated.current.interfaceAddress
          ? "" : !requiredChoices.interfaceAddress && interfaces.length > 0 ? (matching?.address ?? interfaces[0].address) : "");
      }
      return;
    }
    if (receiverStatus?.installed !== true) return;
    if (interfaces.some(value => value.address === localAddress)) {
      const choices = validBootstrapPairs.filter(pair => pair.local.address === localAddress);
      if (choices.some(pair => pair.receiver.address === receiverAddress)) return;
      setReceiverAddress(choices.length === 1 ? choices[0].receiver.address : "");
      return;
    }
    if (validBootstrapPairs.length === 1) {
      setLocalAddress(validBootstrapPairs[0].local.address);
      setReceiverAddress(validBootstrapPairs[0].receiver.address);
    } else {
      setLocalAddress(""); setReceiverAddress("");
    }
  }, [interfaces, localAddress, method, receiverAddress, receiverStatus?.installed, requiredChoices.interfaceAddress, validBootstrapPairs]);

  const discoverCandidates = async (automatic = false) => {
    const local = interfaces.find(value => value.address === localAddress);
    if (!local) return;
    const generation = ++discoveryGeneration.current;
    setLoading(true); setCandidates([]);
    if (backgroundStartMode && peerSelectionSource.current === "candidate") {
      peerSelectionSource.current = null; peerManuallyEdited.current = false; setPeer("");
    }
    if (!automatic) setLocalError("");
    setAddressNotice(strings.network.searchingCandidates);
    try {
      const values = await invokeApp<NetworkCandidate[]>("discover_network_receivers", { localAddress });
      if (discoveryGeneration.current !== generation) return;
      const usable = values.filter(value => (!bindingReference || !value.bindingReference || value.bindingReference === bindingReference) && endpointFitsInterface(value.endpoint, local));
      setCandidates(usable);
      if (!peerManuallyEdited.current && usable.length === 1) {
        peerSelectionSource.current = "candidate";
        setPeer(usable[0].endpoint);
      }
      setAddressNotice(usable.length === 1 ? strings.network.oneUnverifiedCandidate
        : usable.length > 1 ? strings.network.manyUnverifiedCandidates
          : strings.network.noCandidateSuggestion);
      if (usable.length === 0 && !automatic) setLocalError(strings.network.noReceiverDiscovered);
    } catch (reason) { if (discoveryGeneration.current === generation) { setAddressNotice(""); onError(String(reason)); } }
    finally { if (discoveryGeneration.current === generation) setLoading(false); }
  };
  useEffect(() => {
    if (method !== "paired" || !localAddress) return;
    setCandidates([]);
    if (!peerManuallyEdited.current) setPeer("");
    void discoverCandidates(true);
    return () => {
      discoveryGeneration.current++;
      setLoading(false);
    };
  }, [interfaces, localAddress, method, bindingReference]);
  const submit = (event: React.FormEvent) => {
    event.preventDefault(); setLocalError(""); onError("");
    if (receiverManagerOnly) return;
    if (!localAddress) { setLocalError(strings.network.chooseComputerInterface); return; }
    if (backgroundStartMode) {
      if (!bindingReference) { setLocalError(strings.network.choosePairedBinding); return; }
      const local = interfaces.find(value => value.address === localAddress);
      if (!isIpv4Endpoint(peer)) { setLocalError(strings.network.chooseCandidateOrIpv4); return; }
      if (!endpointFitsInterface(peer, local)) { setLocalError(strings.network.endpointOutsideSubnet); return; }
      // A user-initiated connect happens while the phone is awake; it must not demand the standby capability.
      onStart({ localAddress, peer: peer.trim(), bindingReference, backgroundAuthorizationRequired: false });
      return;
    }
    if (method === "bootstrap") {
      if (!receiverStatus?.installed) { setLocalError(strings.network.checkInstallReceiverFirst); return; }
      const receiver = receiverInterfaces.find(value => value.address === receiverAddress);
      if (!serial || !receiver) { setLocalError(strings.network.chooseAuthorizedUsbWithAddress); return; }
      onStart({ localAddress, peer: "", bootstrapSerial: serial, receiverAddress: receiver.address, receiverPrefixLength: receiver.prefixLength });
      return;
    }
    if (!bindingReference) { setLocalError(strings.network.choosePairedBinding); return; }
    const local = interfaces.find(value => value.address === localAddress);
    if (!isIpv4Endpoint(peer)) { setLocalError(strings.network.chooseCandidateOrIpv4); return; }
    if (!endpointFitsInterface(peer, local)) { setLocalError(strings.network.endpointOutsideSubnet); return; }
    onStart({ localAddress, peer: peer.trim(), bindingReference });
  };
  const shownError = error || localError;
  const selectedLocalInterface = interfaces.find(value => value.address === localAddress);
  const peerOutsideSubnet = method === "paired" && isIpv4Endpoint(peer) && !endpointFitsInterface(peer, selectedLocalInterface);
  const currentVersionCode = receiverStatus
    ? receiverStatus.installed
      ? receiverStatus.versionCode ?? (bindingReference && bindingReference === updateCandidate?.bindingReference ? updateCandidate.currentVersionCode : null)
      : null
    : bindingReference && bindingReference === updateCandidate?.bindingReference ? updateCandidate.currentVersionCode : null;
  const currentVersionLabel = receiverStatus?.installed === false ? strings.network.notInstalled
    : currentVersionCode === null ? strings.network.awaitingUsbVerification : String(currentVersionCode);
  const packageVersion = updateCandidate?.versionCode ?? null;
  const receiverUpdateRequiredError = needsReceiverUpdate(receiverError);
  const receiverNeedsUpgrade = (!!receiverStatus?.installed && currentVersionCode !== null && packageVersion !== null && currentVersionCode < packageVersion)
    || (!!serial && receiverUpdateRequiredError && packageVersion !== null);
  const receiverAlreadyCurrent = !receiverUpdateRequiredError && currentVersionCode !== null && packageVersion !== null && currentVersionCode >= packageVersion;
  const receiverNeedsInstall = !!serial && receiverStatus?.installed === false;
  const canRequestUsbInstall = receiverNeedsInstall && !!updateCandidate && !receiverError;
  const canRequestUsbMaintenance = receiverNeedsUpgrade && snapshot.sessionTransport !== "lan" && (!bindingReference || receiverUpdateRequiredError) && !!updateCandidate && (!receiverError || receiverUpdateRequiredError);
  const canRequestUsbUpgrade = receiverNeedsUpgrade && !receiverUpdateRequiredError && bindings.length > 0 && !!updateCandidate && !!bindingReference && !receiverError;
  const canAcceptSelectedOffer = udpMode && offers.active && !!selectedOffer && !!bindingReference;
  const canStart = backgroundStartMode ? method === "paired" && !!bindingReference && endpointFitsInterface(peer, selectedLocalInterface)
    : method === "bootstrap"
    ? !!serial && receiverStatus?.installed === true && !!selectedBootstrapPair
    : !!bindingReference && endpointFitsInterface(peer, selectedLocalInterface);
  const backgroundTrustTarget: BackgroundTrustTarget | null = audioSessionActive
    && snapshot.sessionConnectionTransport === "wireless"
    && snapshot.sessionReceiverBinding && typeof snapshot.sessionGeneration === "number" && Number.isSafeInteger(snapshot.sessionGeneration)
      ? { target: "activeSession", bindingReference: snapshot.sessionReceiverBinding, sessionGeneration: snapshot.sessionGeneration }
      : !audioSessionActive && bindingReference && localAddress && endpointFitsInterface(peer, selectedLocalInterface)
        ? { target: "receiver", bindingReference, localAddress, peer: peer.trim() }
        : null;
  const backgroundTrustTargetKey = backgroundTrustTarget ? JSON.stringify(backgroundTrustTarget) : "";
  useLayoutEffect(() => {
    if (backgroundTrustTargetKey === backgroundTrustTargetKeyRef.current) return;
    const previousKey = backgroundTrustTargetKeyRef.current;
    const pendingRevoke = pendingBackgroundRevokeTargetRef.current;
    const preservingRevokedSession = !!pendingRevoke && pendingRevoke.key === previousKey
      && pendingRevoke.target.target === "activeSession" && !hasActiveSession(snapshotRef.current)
      && (!backgroundTrustTarget || backgroundTrustTarget.bindingReference === pendingRevoke.target.bindingReference);
    backgroundTrustTargetKeyRef.current = backgroundTrustTargetKey;
    if (!preservingRevokedSession) {
      backgroundTrustGeneration.current++;
      setBackgroundTrust(null); setBackgroundTrustError(""); setBackgroundTrustNotice(""); setConfirmBackgroundTrustRevoke(false); setBackgroundTrustBusy(false);
    }
  }, [backgroundTrustTargetKey]);
  useLayoutEffect(() => {
    if (backgroundTrust && backgroundTrust.value.bindingReference !== bindingReference) {
      setBackgroundTrust(null); setBackgroundTrustNotice(""); setBackgroundTrustError("");
    }
  }, [bindingReference]);
  const operateBackgroundTrust = async (revoke: boolean) => {
    const target = backgroundTrustTarget;
    const targetKey = backgroundTrustTargetKey;
    if (!target || !targetKey || backgroundTrustBusy) return;
    const generation = ++backgroundTrustGeneration.current;
    if (revoke) pendingBackgroundRevokeTargetRef.current = { key: targetKey, target };
    setBackgroundTrustBusy(true); setBackgroundTrust(null); setBackgroundTrustError(""); setBackgroundTrustNotice("");
    setConfirmBackgroundTrustRevoke(false);
    const current = () => generation === backgroundTrustGeneration.current && targetKey === backgroundTrustTargetKeyRef.current;
    const matchesRequest = (value: BackgroundTrustStatus) => value.target === target.target
      && value.bindingReference === target.bindingReference
      && value.sessionGeneration === (target.target === "activeSession" ? target.sessionGeneration : null);
    try {
      const value = await invokeApp<BackgroundTrustStatus>(revoke ? "revoke_background_trust" : "query_background_trust", { target });
      if (!matchesRequest(value)) throw new Error(strings.network.backgroundTrustTargetMismatch);
      const expectedSessionEnd = revoke && target.target === "activeSession"
        && pendingBackgroundRevokeTargetRef.current?.key === targetKey
        && !hasActiveSession(snapshotRef.current)
        && (snapshotRef.current.sessionGeneration === null || snapshotRef.current.sessionGeneration !== target.sessionGeneration)
        && (!backgroundTrustTarget || backgroundTrustTarget.bindingReference === target.bindingReference);
      if (!current() && !expectedSessionEnd) return;
      setBackgroundTrust({ value, checkedAt: Date.now(), targetKey });
      setBackgroundTrustError("");
      if (revoke) setBackgroundTrustNotice(strings.network.backgroundTrustRevokeAck);
    } catch (reason) {
      const expectedSessionEnd = revoke && target.target === "activeSession"
        && pendingBackgroundRevokeTargetRef.current?.key === targetKey
        && !hasActiveSession(snapshotRef.current)
        && (!backgroundTrustTarget || backgroundTrustTarget.bindingReference === target.bindingReference);
      if (current() || expectedSessionEnd) {
        setBackgroundTrust(null);
        setBackgroundTrustError(`${strings.network.backgroundTrustUnknown} ${String(reason)}`);
        setBackgroundTrustNotice("");
      }
    } finally {
      if (revoke && pendingBackgroundRevokeTargetRef.current?.key === targetKey) pendingBackgroundRevokeTargetRef.current = null;
      if (current() || !hasActiveSession(snapshotRef.current)) setBackgroundTrustBusy(false);
    }
  };
  const requestUsbOperation = (kind: ReceiverUsbOperation["kind"]) => {
    if (!serial || !updateCandidate) return;
    onReceiverOperation({
      kind, serial, ...(kind === "upgrade" ? { bindingReference } : {}),
      targetVersionCode: updateCandidate.versionCode, returnPanel: receiverManagerOnly ? "receiver" : setupWizard ? "setup" : "network",
    });
  };
  const choiceLabels = bindingChoiceLabels(bindings);
  const ownRowMessages: string[] = [strings.network.rowNotFound, strings.network.manyUnverifiedCandidates, strings.network.chooseComputerInterface, strings.network.connectOnDevice];
  const pairedServiceStopped = method === "paired" && !!serial && receiverStatus?.installed === true && !receiverStatus.serviceActive;

  const unauthorizedUsb = usbSeenDevices.some(device => device.state === "unauthorized" || device.statusText.includes("未授权"));
  const rowRefs = bindings;
  const listenerBinding = rowRefs.length === 1 ? rowRefs[0] : rowRefs.includes(bindingReference) ? bindingReference : rowRefs[0] ?? "";
  const liveOffers = offers.offers.filter(offer => !dismissedOffers.includes(offer.id));
  const offerBinding = offerBindingFor(offers, rowRefs);
  const offerRow = (offer: { endpoint: string }) => offerRowFor(offer, offerBinding, rowRefs, snapshot.presence ?? []);
  const unmatchedOffers = liveOffers.filter(offer => !offerRow(offer));
  // A target only owns later errors while the listener choice it was clicked under is unchanged.
  const targetKey = `${localAddress}|${listenerBinding}`;
  const targetRef = rowTarget.key === null || rowTarget.key === targetKey ? rowTarget.reference : "";
  const selectRow = (reference: string) => setRowTarget({ reference, key: targetKey });
  const selectedBindingIsHarmony = !!(bindingReference && harmonyBindingReferences(bindingProfiles).includes(bindingReference));
  const generalDiscoverySummary = error ? wirelessDiscoverySummary(error, selectedBindingIsHarmony) : null;
  const localDiscoverySummary = localError ? wirelessDiscoverySummary(localError, selectedBindingIsHarmony) : null;
  const errorBlock = <>{error ? <ErrorDetails id="network-flow-error" className="network-error" summary={generalDiscoverySummary ?? (needsReceiverUpdate(error) || errorDetail(error) !== error ? receiverErrorMessage(error) : strings.app.connectionNotCompleted)} details={errorDetail(error)} summaryRef={alertRef} />
    : localError && <p id="network-flow-error" ref={alertRef} className="inline-error network-error" role="alert" tabIndex={-1}>{localDiscoverySummary ?? receiverErrorMessage(localError)}</p>}</>;
  const advanced = <>
  <div className="network-primary">
    {receiverManagerOnly && <ReceiverAppManager
      snapshot={snapshot} busy={busy} candidateLoading={candidateLoading} receiverAction={receiverAction} receiverError={receiverError}
      serial={serial} setSerial={setSerial} onReceiverSerialChange={onReceiverSerialChange} receiverStatus={receiverStatus}
      receiverNeedsUpgrade={receiverNeedsUpgrade} receiverAlreadyCurrent={receiverAlreadyCurrent} updateCandidateError={updateCandidateError}
      usbDevices={usbDevices} unauthorizedUsb={unauthorizedUsb} updateCandidate={updateCandidate} checkReceiver={checkReceiver}
      canRequestUsbInstall={canRequestUsbInstall} canRequestUsbMaintenance={canRequestUsbMaintenance} canRequestUsbUpgrade={canRequestUsbUpgrade}
      requestUsbOperation={requestUsbOperation} onRefreshDevices={onRefreshDevices} receiverOperationResult={receiverOperationResult}
      currentVersionLabel={currentVersionLabel} choiceLabels={choiceLabels} bindings={bindings.filter(reference => !tabletBindings.includes(reference))} bindingReference={bindingReference} setBindingReference={setBindingReference}
      onClearErrors={() => { setLocalError(""); onError(""); }} bindingResetPreview={bindingResetPreview}
      bindingResetResult={bindingResetResult} bindingResetError={bindingResetError} bindingResetLoading={bindingResetLoading}
      bindingResetBusy={bindingResetBusy} previewBindingReset={previewBindingReset} invalidateBindingReset={invalidateBindingReset}
      confirmBindingReset={confirmBindingReset} tabletBindings={tabletBindings} forgetTabletDisabled={busy || audioSessionActive} onForgetTablet={setForgetTablet}
    />}
    {pairedServiceStopped && <div className="network-recovery" role="status">
      <span>{strings.network.receiverServiceStopped}</span>
      <button type="button" className="text-button" disabled={busy} onClick={() => { methodManuallySelected.current = true; setMethod("bootstrap"); }}>{strings.network.startSelectedPhoneOverUsb}</button>
    </div>}
    {receiverManagerOnly && errorBlock}
    {busy && !receiverOperationBusy && <p className="network-loading" role="status" aria-live="polite"><LoaderCircle className="spin" size={15} />{receiverAction === "checking" ? strings.network.checkingReceiver : candidateLoading ? strings.network.checkingBundledVersion : strings.network.readingNetworkInfo}</p>}
    {!receiverManagerOnly && udpMode && unmatchedOffers.length > 0 && <section className="receiver-manager offer-manager" aria-label={strings.network.offerListenerLabel}>
      <div className="receiver-status-row">
        <div className="receiver-status-copy" role="status" aria-live="polite">
          <strong>{offers.active ? strings.network.listeningAt(offers.interfaceAddress ?? strings.network.networkInterface) : strings.network.allowBoundPhone}</strong>
          <small>{offers.active
            ? offers.offers.length > 1 ? strings.network.multipleRequests : offers.offers.length === 1 ? strings.network.confirmRequestOnPc : strings.network.waitPhoneReceive
            : bindings.length === 0 ? strings.network.firstUseBindOverUsb : strings.network.phoneCanStartOneTap}</small>
        </div>
      </div>
      {offers.active && <>
        {offers.offers.length > 0
          ? <div className="candidate-list" aria-label={strings.network.unverifiedPhoneRequests}>
              {offers.offers.map(offer => <button type="button" key={offer.id} disabled={busy || audioSessionActive} aria-pressed={selectedOffer?.id === offer.id} onClick={() => setSelectedOfferId(offer.id)}>
                <span>{offer.endpoint}</span><small>{strings.network.unverifiedPhoneRequest(selectedOffer?.id === offer.id)}</small>
              </button>)}
            </div>
          : <p className="network-hint">{strings.network.waitPhoneReceive}</p>}
        <p className="network-hint">{bindings.length === 0 ? strings.network.noSavedBinding
          : bindingReference ? strings.network.useBindingWhenAccepted(bindingLabel(bindingReference))
            : strings.network.multipleSavedBindings}</p>
        {offers.offers.length > 1 && !selectedOffer && <p className="network-hint">{strings.network.chooseRequestToAccept}</p>}
        {audioSessionActive && <p className="network-hint">{strings.network.cannotAcceptDuringAudio}</p>}
      </>}
    </section>}
  </div>
  <div className="network-options">
      {!setupWizard && udpMode && <details className="background-trust-disclosure">
        <summary>{strings.network.backgroundTrustTitle}</summary>
        <section className="background-trust" aria-label={strings.network.backgroundTrustTitle}>
        {backgroundTrustTarget ? <>
          <small>{backgroundTrustTarget.target === "activeSession"
            ? strings.network.backgroundTrustScopeActive(backgroundTrustTarget.sessionGeneration)
            : strings.network.backgroundTrustScopeReceiver(backgroundTrustTarget.localAddress, backgroundTrustTarget.peer)}</small>
          <small>{bindingLabel(backgroundTrustTarget.bindingReference)}</small>
          <div className="background-trust-actions">
            <button className="dialog-secondary" type="button" disabled={busy} onClick={() => void operateBackgroundTrust(false)}>{strings.network.backgroundTrustQuery}</button>
            <button className="dialog-secondary" type="button" disabled={busy} onClick={() => setConfirmBackgroundTrustRevoke(true)}>{strings.network.backgroundTrustRevoke}</button>
          </div>
          {backgroundTrust && <div className="background-trust-result" role="status" aria-live="polite">
            <span>{backgroundTrustKindLabel(backgroundTrust.value.kind)} · {backgroundTrustPersistenceLabel(backgroundTrust.value.persistence)}</span>
            <small>{backgroundTrustRemaining(backgroundTrust.value.remainingMs)}</small>
            <small>{strings.network.backgroundTrustVerifiedAt(new Date(backgroundTrust.checkedAt).toLocaleTimeString())}</small>
            {backgroundTrust.value.kind === "none" && backgroundTrust.value.target === "activeSession" && !audioSessionActive && <small>{strings.network.backgroundTrustRecent}</small>}
            {backgroundTrustNotice && <small>{backgroundTrustNotice}</small>}
          </div>}
          {confirmBackgroundTrustRevoke && <div className="background-trust-confirm" role="group" aria-label={strings.network.backgroundTrustConfirmTitle}>
            <p>{strings.network.backgroundTrustConfirmBody(
              backgroundTrustTarget.target === "activeSession"
                ? strings.network.backgroundTrustScopeActive(backgroundTrustTarget.sessionGeneration)
                : strings.network.backgroundTrustScopeReceiver(backgroundTrustTarget.localAddress, backgroundTrustTarget.peer),
              bindingReferenceLabel(backgroundTrustTarget.bindingReference))}</p>
            <div className="background-trust-actions">
              <button className="dialog-secondary" type="button" disabled={busy} onClick={() => setConfirmBackgroundTrustRevoke(false)}>{strings.network.backgroundTrustCancel}</button>
              <button className="primary-button" type="button" disabled={busy} onClick={() => void operateBackgroundTrust(true)}>{strings.network.backgroundTrustConfirm}</button>
            </div>
          </div>}
        </> : backgroundTrust?.value.target === "activeSession" && !audioSessionActive
          ? <div className="background-trust-result" role="status" aria-live="polite">
              <strong>{backgroundTrustKindLabel(backgroundTrust.value.kind)} · {backgroundTrustPersistenceLabel(backgroundTrust.value.persistence)}</strong>
              <small>{strings.network.backgroundTrustScopeActive(backgroundTrust.value.sessionGeneration ?? 0)} · {backgroundTrust.value.bindingReference}</small>
              <small>{backgroundTrustRemaining(backgroundTrust.value.remainingMs)}</small>
              <small>{strings.network.backgroundTrustVerifiedAt(new Date(backgroundTrust.checkedAt).toLocaleTimeString())}</small>
              <small>{strings.network.backgroundTrustRecent}</small>
              {backgroundTrustNotice && <small>{backgroundTrustNotice}</small>}
            </div>
          : <small>{strings.network.backgroundTrustNoTarget}</small>}
        {backgroundTrustBusy && <small role="status">{strings.network.checking}</small>}
        {backgroundTrustError && <ErrorDetails summary={strings.network.backgroundTrustUnknown} details={backgroundTrustError} />}
        </section>
      </details>}
      {!receiverManagerOnly && !backgroundStartMode && <div className="network-methods" role="group" aria-label={strings.network.receiverConnectionMode}>
          <button type="button" aria-pressed={method === "bootstrap"} disabled={busy || backgroundStartMode} onClick={() => { methodManuallySelected.current = true; setMethod("bootstrap"); onError(""); setLocalError(""); }}>{strings.network.usbFirstBinding}</button>
        <button type="button" aria-pressed={method === "paired"} disabled={busy || bindings.length === 0} onClick={() => { methodManuallySelected.current = true; setMethod("paired"); onError(""); setLocalError(""); }}>{strings.network.connectPairedPhone}</button>
      </div>}
      {!receiverManagerOnly && <label className="network-field">{strings.network.computerInterface}
        <select required value={localAddress} disabled={busy} onChange={event => { setLocalAddress(event.target.value); setCandidates([]); if (backgroundStartMode || !peerManuallyEdited.current) { peerSelectionSource.current = null; peerManuallyEdited.current = false; setPeer(""); } backgroundChoiceInvalidated.current.interfaceAddress = false; setLocalError(""); onError(""); }} aria-invalid={!!shownError && !localAddress || undefined} aria-describedby={shownError ? "network-flow-error" : undefined}>
          <option value="">{strings.network.chooseIpv4Interface}</option>
          {interfaces.map(value => <option key={`${value.index}-${value.address}`} value={value.address}>{value.name} · {value.address}/{value.prefixLength}</option>)}
        </select>
      </label>}
      {method === "bootstrap" ? <>
        {!receiverManagerOnly && <label className="network-field">{strings.network.authorizedOnlineUsb}
          <select required value={serial} disabled={busy} onChange={event => { invalidateBindingReset(); setSerial(event.target.value); onReceiverSerialChange(event.target.value); setLocalError(""); onError(""); }} aria-invalid={!!shownError && !serial || undefined} aria-describedby={shownError ? "network-flow-error" : undefined}>
            <option value="">{strings.network.chooseUsbPlaceholder}</option>
            {usbDevices.map(device => <option key={device.serial} value={device.serial}>{device.displayName}</option>)}
          </select>
        </label>}
        {!receiverManagerOnly && serial && <section className="receiver-manager" aria-label={strings.network.receiverManagement}>
          <div className="receiver-status-row">
            <div className="receiver-status-copy" role="status" aria-live="polite">
              <strong>{receiverOperationBusy ? strings.network.installingAndVerifying : receiverAction === "checking" ? strings.network.checkingReceiver : receiverError ? strings.network.receiverCheckFailed : !receiverStatus ? strings.network.waitingReceiverCheck : !receiverStatus.installed ? strings.network.receiverNotInstalled : receiverStatus.serviceActive ? receiverStatus.healthy ? strings.network.receiverHealthy : strings.network.receiverUnhealthy : strings.network.receiverStopped}</strong>
              {receiverStatus?.installed && <small>{[receiverStatus.versionName, receiverStatus.versionCode === null ? "" : strings.network.versionCode(receiverStatus.versionCode), receiverStatus.foreground ? strings.network.foregroundService : ""].filter(Boolean).join(" · ")}</small>}
              {receiverStatus?.audioActive && <small>{strings.network.audioActiveNotPlaying}</small>}
              {receiverStatus && !receiverStatus.healthy && <ErrorDetails summary={strings.app.operationNotCompleted} details={receiverStatus.error || receiverStatus.message} />}
              {!receiverManagerOnly && receiverNeedsUpgrade && <small>{strings.network.oldCompatibleUsbUpgrade}</small>}
            </div>
            <div className="receiver-status-actions">
              <button className="dialog-secondary" type="button" disabled={busy} onClick={() => void checkReceiver(serial)}>{receiverAction === "checking" ? strings.network.checking : strings.network.checkStatus}</button>
              {!receiverManagerOnly && canRequestUsbInstall && <button className="primary-button" type="button" disabled={busy} onClick={() => requestUsbOperation("install")}>{strings.network.installReceiver(updateCandidate.versionCode)}</button>}
              {!receiverManagerOnly && receiverNeedsUpgrade && <button className="primary-button" type="button" disabled={busy} onClick={onOpenReceiverManager}>{strings.network.usbUpgradeOptions}</button>}
            </div>
          </div>
          {receiverError && <ErrorDetails className="receiver-error" summary={needsReceiverUpdate(receiverError) ? receiverErrorMessage(receiverError) : strings.app.operationNotCompleted} details={receiverError} summaryRef={alertRef} />}
          {!receiverManagerOnly && receiverNeedsInstall && <p className="network-note">{strings.network.installPackageFirstVerify}</p>}
          {!receiverManagerOnly && receiverNeedsUpgrade && <button type="button" className="text-button" disabled={busy} onClick={onOpenReceiverManager}>{strings.network.openUsbUpgradeManager}</button>}
        </section>}
        {!receiverManagerOnly && <label className="network-field">{strings.network.phoneCurrentIpv4}
          <select required value={receiverAddress} disabled={busy || !serial || receiverStatus?.installed !== true} onChange={event => { setReceiverAddress(event.target.value); setLocalError(""); onError(""); }} aria-invalid={!!shownError && !receiverAddress || undefined} aria-describedby={shownError ? "network-flow-error" : undefined}>
            <option value="">{strings.network.choosePhoneInterface}</option>
            {compatibleReceiverInterfaces.map(value => <option key={`${value.interfaceIndex}-${value.address}`} value={value.address}>{value.interfaceName} · {value.address}/{value.prefixLength}</option>)}
          </select>
        </label>}
        {!receiverManagerOnly && <p className="network-note">{strings.network.onlySameSubnetPhoneAddresses}</p>}
      </> : <>
        <label className="network-field">{strings.network.pairedReceiver}
          <select required value={bindingReference} disabled={busy} onChange={event => { setBindingReference(event.target.value); backgroundChoiceInvalidated.current.bindingReference = false; setLocalError(""); onError(""); }} aria-invalid={!!shownError && !bindingReference || undefined} aria-describedby={shownError ? "network-flow-error" : undefined}>
            <option value="">{strings.network.chooseBinding}</option>
            {bindings.map(value => <option key={value} value={value}>{choiceLabels.get(value)}</option>)}
          </select>
        </label>
        <BindingReferenceList bindings={bindings} />
        <label className="network-field">{strings.network.receiverIpv4Endpoint}
          <input required value={peer} disabled={busy} onChange={event => { peerManuallyEdited.current = true; peerSelectionSource.current = "manual"; setPeer(event.target.value); setLocalError(""); onError(""); }} placeholder="192.0.2.20:45678" autoComplete="off" inputMode="decimal" aria-invalid={!!shownError && !isIpv4Endpoint(peer) || peerOutsideSubnet || undefined} aria-describedby={`network-peer-hint${peerOutsideSubnet ? " network-peer-network-warning" : ""}${shownError ? " network-flow-error" : ""}`} />
        </label>
        <small id="network-peer-hint" className="network-hint">{strings.network.addressSuggestionNeedsConnection}</small>
        {snapshot.settings.lastReceiverEndpoint && <small className="network-hint">{strings.network.lastReceiverHint(snapshot.settings.lastReceiverEndpoint)}</small>}
        {(snapshot.presence ?? []).map(entry => <small className="network-hint" key={entry.bindingReference}>{strings.network.presenceLine(entry.online, entry.lastAddress, entry.lastSeenUnix)}</small>)}
        {peerOutsideSubnet && <small id="network-peer-network-warning" className="network-validation-warning">{strings.network.invalidSubnetConnectDisabled}</small>}
        <p className="network-hint" role="status" aria-live="polite">{addressNotice}</p>
        <button className="text-button network-refresh" type="button" onClick={() => void discoverCandidates()} disabled={busy || !localAddress}><Search size={15} />{strings.network.searchAddressAgain}</button>
        {candidates.length > 0 && <div className="candidate-list" aria-label={strings.network.unverifiedDiscoveryCandidates}>{candidates.map(candidate => <button type="button" key={candidate.endpoint} disabled={busy} aria-pressed={peer === candidate.endpoint} onClick={() => { peerManuallyEdited.current = true; peerSelectionSource.current = "candidate"; setPeer(candidate.endpoint); if (candidate.bindingReference) setBindingReference(candidate.bindingReference); setLocalError(""); onError(""); }}><span>{candidate.endpoint}</span><small>{candidate.bindingReference ? strings.network.verifiedCandidate : strings.network.unverifiedCandidate}</small></button>)}</div>}
      </>}
      {!receiverManagerOnly && <button className="text-button network-refresh" type="button" onClick={() => void loadNetworkInfo()} disabled={busy}><Search size={15} />{strings.network.refreshInterfacesAndBindings}</button>}
      {!receiverManagerOnly && <button className="primary-button network-connect" type={canAcceptSelectedOffer ? "button" : "submit"} disabled={busy || (!canStart && !canAcceptSelectedOffer)} onClick={canAcceptSelectedOffer ? () => { if (selectedOffer && bindingReference) onAcceptOffer(selectedOffer.id, bindingReference); } : undefined}>{disabled ? strings.network.processing : canAcceptSelectedOffer ? strings.network.acceptSelectedPhone : !canStart && offers.active ? strings.network.waitPhoneReceive : backgroundStartMode ? strings.app.backgroundStartConnect : method === "bootstrap" ? strings.network.firstBindAndConnect : strings.network.connectReceiverDirectly}</button>}
      </div>
  </>;
  const listenerEligible = !setupWizard && !receiverManagerOnly && !audioSessionActive && !disabled && bindingsLoaded
    && snapshot.connectionTransport === "wireless" && !!localAddress && !!listenerBinding;
  useEffect(() => {
    if (!listenerEligible) return;
    void offerListener.ensure(`${localAddress}|${listenerBinding}`, snapshotRef.current.wirelessConnectionOffers.active,
      () => listenerCall.current(localAddress, true, listenerBinding, true), restoreListener);
  }, [offerListener, listenerEligible, localAddress, listenerBinding]);
  useEffect(() => {
    offerListener.open();
    return () => offerListener.release(restoreListener);
  }, [offerListener]);
  useEffect(() => {
    if (bindingsLoaded && rowTarget.reference && rowTarget.key === null && localAddress && listenerBinding) {
      setRowTarget({ reference: rowTarget.reference, key: `${localAddress}|${listenerBinding}` });
    }
  }, [bindingsLoaded, rowTarget.reference, rowTarget.key, localAddress, listenerBinding]);
  const autoAcceptOffer = useEffectEvent((offerId: string, reference: string) => {
    selectRow(reference);
    onAcceptOffer(offerId, reference);
  });
  useEffect(() => {
    if (!snapshot.settings.autoAcceptPairedOffers || setupWizard || receiverManagerOnly || !bindingsLoaded || busy || audioSessionActive) return;
    for (const offer of liveOffers) {
      if (autoAcceptedOfferIds.current.has(offer.id)) continue;
      const matchedRef = offerRowFor(offer, offerBinding, rowRefs, snapshot.presence ?? []);
      if (!matchedRef) continue;
      autoAcceptedOfferIds.current.add(offer.id);
      autoAcceptOffer(offer.id, matchedRef);
      return;
    }
  }, [snapshot.settings.autoAcceptPairedOffers, setupWizard, receiverManagerOnly, bindingsLoaded, busy, audioSessionActive, liveOffers, offerBinding, rowRefs, snapshot.presence]);
  const rowErrorFor = (reference: string): DeviceRowError | null => {
    if (!error || targetRef !== reference) return null;
    const isHarmonyRow = harmonyBindingReferences(bindingProfiles).includes(reference);
    const discoverySummary = wirelessDiscoverySummary(error, isHarmonyRow);
    if (discoverySummary) {
      return { summary: discoverySummary, details: ownRowMessages.includes(error) ? "" : errorDetail(error) };
    }
    return ownRowMessages.includes(error) ? { summary: error, details: "" }
      : { summary: needsReceiverUpdate(error) || errorDetail(error) !== error ? receiverErrorMessage(error) : strings.app.connectionNotCompleted, details: errorDetail(error) };
  };
  const rowErrorShown = !!error && rowRefs.includes(targetRef);
  const deviceList = audioSessionActive ? <section className="connection-entry">
    <p>{strings.network.phoneAlreadyConnected}</p>
    <button className="dialog-secondary" type="button" onClick={onClose}>{strings.network.done}</button>
  </section> : bindingsLoaded && rowRefs.length === 0 ? <section className="connection-entry">
    <button className="primary-button" type="button" disabled={busy} onClick={onAddDevice}>{strings.network.addDeviceUsb}</button>
    {errorBlock}
  </section> : <section className="saved-devices">
    {unmatchedOffers.length > 0 && <div className="unmatched-offers" role="region" aria-label={strings.network.unmatchedOfferTitle}>
      {unmatchedOffers.map(offer => {
        const chosenBinding = (offerBindings[offer.id] && rowRefs.includes(offerBindings[offer.id]))
          ? offerBindings[offer.id]
          : (bindingReference && rowRefs.includes(bindingReference) ? bindingReference : rowRefs[0] ?? "");
        return <div key={offer.id} className="device-row is-request unmatched-offer-card">
          <div className="device-row-main">
            <div className="device-row-copy">
              <strong>{strings.network.unmatchedOfferTitle}</strong>
              <small>{offer.endpoint}</small>
            </div>
            <div className="device-row-actions">
              <button className="dialog-secondary" type="button" disabled={busy} onClick={() => setDismissedOffers(current => [...current, offer.id])}>{strings.network.declineRequest}</button>
              <button className="primary-button" type="button" disabled={busy || !chosenBinding} onClick={() => { if (!chosenBinding) return; selectRow(chosenBinding); onAcceptOffer(offer.id, chosenBinding); }}>{strings.network.acceptRequest}</button>
            </div>
          </div>
          <label className="unmatched-offer-select">
            <span>{strings.network.unmatchedOfferSelectDevice}</span>
            <select value={chosenBinding} disabled={busy} onChange={event => {
              const value = event.target.value;
              setOfferBindings(current => ({ ...current, [offer.id]: value }));
              setBindingReference(value);
            }}>
              {rowRefs.map(reference => <option key={reference} value={reference}>{choiceLabels.get(reference) ?? bindingLabel(reference)}</option>)}
            </select>
          </label>
        </div>;
      })}
    </div>}
    <ul>{rowRefs.map(reference => <SavedDeviceRow key={reference} label={choiceLabels.get(reference) ?? bindingLabel(reference)}
      online={(snapshot.presence ?? []).some(entry => entry.bindingReference === reference && entry.online)}
      offer={liveOffers.find(offer => offerRow(offer) === reference) ?? null} error={rowErrorFor(reference)} errorRef={alertRef} busy={busy}
      highlighted={!!backgroundChoicePrefill.bindingReference && backgroundChoicePrefill.bindingReference === reference}
      connecting={disabled && targetRef === reference} onConnect={() => { selectRow(reference); onConnect(reference, localAddress); }}
      onAccept={() => { const offer = liveOffers.find(value => offerRow(value) === reference); if (!offer) return; selectRow(reference); onAcceptOffer(offer.id, reference); }}
      onDecline={() => { const offer = liveOffers.find(value => offerRow(value) === reference); if (offer) setDismissedOffers(current => [...current, offer.id]); }} />)}</ul>
    {offers.active && <p className="network-hint saved-devices-hint">{strings.network.connectFromPhoneHint}</p>}
    {!rowErrorShown && errorBlock}
    <button className="text-button saved-devices-add" type="button" disabled={busy} onClick={onAddDevice}>{strings.network.addDeviceUsb}</button>
  </section>;
  const moreOptions = <div className="network-primary">
    <label className="network-field">{strings.network.computerInterface}
      <select required value={localAddress} disabled={busy} onChange={event => { setLocalAddress(event.target.value); setCandidates([]); if (backgroundStartMode || !peerManuallyEdited.current) { peerSelectionSource.current = null; peerManuallyEdited.current = false; setPeer(""); } backgroundChoiceInvalidated.current.interfaceAddress = false; setLocalError(""); onError(""); }} aria-invalid={!!shownError && !localAddress || undefined} aria-describedby={shownError ? "network-flow-error" : undefined}>
        <option value="">{strings.network.chooseIpv4Interface}</option>
        {interfaces.map(value => <option key={`${value.index}-${value.address}`} value={value.address}>{value.name} · {value.address}/{value.prefixLength}</option>)}
      </select>
    </label>
    {bindings.length > 0 && <>
      <label className="network-field">{strings.network.pairedReceiver}
        <select required value={bindingReference} disabled={busy} onChange={event => { setBindingReference(event.target.value); backgroundChoiceInvalidated.current.bindingReference = false; setLocalError(""); onError(""); }} aria-invalid={!!shownError && !bindingReference || undefined} aria-describedby={shownError ? "network-flow-error" : undefined}>
          <option value="">{strings.network.chooseBinding}</option>
          {bindings.map(value => <option key={value} value={value}>{choiceLabels.get(value)}</option>)}
        </select>
      </label>
      <label className="network-field">{strings.network.receiverIpv4Endpoint}
        <input required value={peer} disabled={busy} onChange={event => { peerManuallyEdited.current = true; peerSelectionSource.current = "manual"; setPeer(event.target.value); setLocalError(""); onError(""); }} placeholder="192.168.1.2:45678" autoComplete="off" inputMode="decimal" aria-invalid={!!shownError && !isIpv4Endpoint(peer) || peerOutsideSubnet || undefined} />
      </label>
      {peerOutsideSubnet && <small className="network-validation-warning">{strings.network.invalidSubnetConnectDisabled}</small>}
      <div className="network-more-actions">
        <button className="text-button network-refresh" type="button" onClick={() => void loadNetworkInfo()} disabled={busy}><Search size={15} />{strings.network.refreshInterfacesAndBindings}</button>
        <button className="primary-button network-connect" type="submit" disabled={busy || !canStart}>{disabled ? strings.network.processing : strings.network.connectReceiverDirectly}</button>
      </div>
    </>}
  </div>;
  return <><Modal title={setupWizard ? strings.network.dialogSetup : receiverManagerOnly ? strings.network.dialogReceiverManager : strings.network.dialogWirelessReceiver} onClose={onClose} className={`network-dialog${setupWizard ? " setup-wizard-dialog" : ""}`}>
    <form className="network-pane" onSubmit={submit}>
      {setupWizard && <NetworkSetupWizard
        step={setupStep} stepRef={setupStepRef} setStep={setSetupStep} busy={busy} serial={serial} setSerial={setSerial}
        onReceiverSerialChange={onReceiverSerialChange} usbDevices={usbDevices} unauthorizedUsb={unauthorizedUsb}
        onRefreshDevices={onRefreshDevices} receiverAction={receiverAction} receiverError={receiverError} receiverStatus={receiverStatus}
        receiverNeedsUpgrade={receiverNeedsUpgrade} receiverOperationResult={receiverOperationResult} updateCandidate={updateCandidate}
        candidateLoading={candidateLoading} updateCandidateError={updateCandidateError} canRequestUsbInstall={canRequestUsbInstall}
        audioSessionActive={audioSessionActive} checkReceiver={checkReceiver} error={error} localError={localError} alertRef={alertRef}
        onInstallOrUpgrade={requestUsbOperation} onUsbPair={async (targetSerial: string) => {
          setLoading(true); setLocalError(""); onError("");
          try {
            const bindingRef = await invokeApp<string>("pair_usb_receiver", { serial: targetSerial });
            await loadNetworkInfo();
            if (onPaired) onPaired(bindingRef);
            else onClose();
          } catch (pairError) {
            setLocalError(String(pairError));
          } finally {
            setLoading(false);
          }
        }} onClearErrors={() => { setLocalError(""); onError(""); }}
      />}
      {!setupWizard && receiverManagerOnly && advanced}
      {!setupWizard && !receiverManagerOnly && deviceList}
      {!setupWizard && !receiverManagerOnly && <details className="network-more" open={moreOpen} onToggle={event => setMoreOpen(event.currentTarget.open)}>
        <summary>{strings.network.more}</summary>
        {moreOptions}
        <div className="network-more-actions">
          <button className="text-button" type="button" disabled={busy} onClick={onOpenReceiverManager}>{strings.network.pairingRepair}</button>
          {tabletBindings.map(reference => <button className="text-button" key={reference} type="button" disabled={busy || audioSessionActive} onClick={() => setForgetTablet(reference)}>{strings.network.forgetTablet} · {choiceLabels.get(reference)}</button>)}
        </div>
      </details>}
      {receiverProgressStage && <div className={`receiver-operation-progress${receiverProgressStage === "failed" ? " is-failed" : ""}`} role={receiverProgressStage === "failed" ? "alert" : "status"} aria-live={receiverProgressStage === "failed" ? "assertive" : "polite"}>
        <span>{receiverProgressLabel}</span>
        {(receiverProgressStage === "checking" || receiverProgressStage === "transferring" || receiverProgressStage === "verifying") && <progress aria-label={receiverProgressLabel} />}
      </div>}
      {!receiverManagerOnly && needsReceiverUpdate([shownError, receiverError, bindingResetError].join(" ")) && <button className="primary-button" type="button" disabled={busy} onClick={onOpenReceiverManager}>{strings.app.upgradePhone}</button>}
    </form>
  </Modal>
    {forgetTablet && <ConfirmDialog title={strings.network.forgetTabletTitle} body={`${bindingReferenceLabel(forgetTablet)} · ${strings.network.forgetTabletBody}`} confirmLabel={strings.network.forgetTablet} busyLabel={strings.network.forgetTabletBusy} busy={forgetTabletBusy} onConfirm={() => void confirmForgetTablet()} onCancel={() => setForgetTablet(null)} />}
  </>;
}
