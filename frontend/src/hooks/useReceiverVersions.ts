import { useEffect, useRef, useState } from "react";
import { invokeApp, isDesktop, isHarmony } from "../appRuntime";
import { adbTarget, preflight } from "../preflight";
import type { Preflight, ReceiverPackageCandidate, Snapshot } from "../appTypes";

/**
 * Installed Receiver versionCode per USB serial (null = not installed), read once when the phone
 * appears, and the first connectable USB phone older than the bundled package.
 */
export function useReceiverVersions(snapshot: Snapshot | null, bindingKey: string) {
  const [installedReceiverVersions, setInstalledReceiverVersions] = useState<Record<string, number | null>>({});
  const [bundledReceiverVersion, setBundledReceiverVersion] = useState<number | null>(null);
  const [checks, setChecks] = useState<Record<string, Preflight>>({});
  const checked = useRef(new Map<string, { bindingKey: string }>());
  const bundledRequested = useRef(false);

  useEffect(() => {
    if (!isDesktop || !snapshot) return;
    // HarmonyOS tablets have no Android Receiver to install or upgrade.
    const usb = snapshot.devices.filter(device => device.transport === "usb" && device.connectable && !isHarmony(device));
    // A phone that leaves and comes back is checked again; no polling in between.
    for (const serial of checked.current.keys()) if (!usb.some(device => device.serial === serial)) checked.current.delete(serial);
    const unchecked = usb.filter(device => checked.current.get(device.serial)?.bindingKey !== bindingKey);
    if (unchecked.length === 0) return;
    if (!bundledRequested.current) {
      bundledRequested.current = true;
      void invokeApp<ReceiverPackageCandidate | null>("receiver_update_candidate").then(candidate => setBundledReceiverVersion(candidate?.versionCode ?? null)).catch(() => {});
    }
    for (const device of unchecked) {
      const serial = device.serial;
      const request = { bindingKey };
      checked.current.set(serial, request);
      void preflight(adbTarget(device, "receiver"))
        .catch((error): Preflight => ({ status: "unknown", detail: String(error) }))
        .then(result => {
          if (checked.current.get(serial) !== request) return;
          setChecks(current => ({ ...current, [serial]: result }));
          setInstalledReceiverVersions(current => ({ ...current, [serial]: result.installedVersion ?? null }));
        });
    }
  }, [snapshot, bindingKey]);

  const outdatedReceiverSerial = bundledReceiverVersion === null ? undefined : snapshot?.devices.find(device => {
    const installed = installedReceiverVersions[device.serial];
    return device.transport === "usb" && device.connectable && !isHarmony(device) && typeof installed === "number" && installed < bundledReceiverVersion;
  })?.serial;
  const rememberInstalledVersion = (serial: string, version: number | null) => {
    checked.current.delete(serial);
    setInstalledReceiverVersions(current => ({ ...current, [serial]: version }));
  };

  return { checks, outdatedReceiverSerial, rememberInstalledVersion };
}
