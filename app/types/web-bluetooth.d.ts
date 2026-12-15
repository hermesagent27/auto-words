/**
 * Minimal Web Bluetooth type declarations.
 * Base TypeScript ships no Web Bluetooth DOM types and this project's tsconfig
 * intentionally includes no @types packages, so declare the surface armBle.ts
 * uses. Definitions mirror the WICG spec loosely; values are read-only to us.
 */

type BluetoothDevice = {
  readonly gatt?: BluetoothRemoteGATTServer;
  addEventListener: ((type: "gattserverdisconnected", listener: (event: Event) => void) => void) & ((type: string, listener: EventListenerOrEventListenerObject) => void);
} & EventTarget;

type BluetoothRemoteGATTServer = {
  readonly connected: boolean;
  connect: () => Promise<BluetoothRemoteGATTServer>;
  disconnect: () => void;
  getPrimaryService: (uuid: string) => Promise<BluetoothRemoteGATTService>;
};

type BluetoothRemoteGATTService = {
  getCharacteristic: (uuid: string) => Promise<BluetoothRemoteGATTCharacteristic>;
};

type BluetoothRemoteGATTCharacteristic = {
  readonly value?: DataView;
  startNotifications: () => Promise<BluetoothRemoteGATTCharacteristic>;
  writeValue: (value: BufferSource) => Promise<void>;
  addEventListener: ((type: "characteristicvaluechanged", listener: (event: Event) => void) => void) & ((type: string, listener: EventListenerOrEventListenerObject) => void);
} & EventTarget;

type BluetoothRequestDeviceOptions = {
  filters?: Array<{ services: string[] }>;
  acceptAllDevices?: boolean;
  optionalServices?: string[];
};

type Bluetooth = {
  requestDevice: (options: BluetoothRequestDeviceOptions) => Promise<BluetoothDevice>;
};

type Navigator = {
  readonly bluetooth: Bluetooth;
};
