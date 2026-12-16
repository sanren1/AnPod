import { invokeApp, isHarmony } from "./appRuntime";
import type { ConnectionTarget, Device, Preflight } from "./appTypes";
import { strings } from "./strings";

export const adbTarget = (device: Device, backend: string): ConnectionTarget => ({
  platform: isHarmony(device) ? "harmony" : "android",
  route: isHarmony(device) ? "hdc" : device.transport === "wifi" ? "wifiAdb" : "usbAdb",
  serial: device.serial, backend,
});

export const preflight = (target: ConnectionTarget) => invokeApp<Preflight>("preflight_connection", { target });

export const preflightMessage = ({ status, detail }: Preflight) =>
  status === "ready" ? "" : [strings.preflight[status], detail].filter(Boolean).join(" ");
