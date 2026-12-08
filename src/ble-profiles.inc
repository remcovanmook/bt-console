/*
 * name, service, write, notify, flags, what. Order matters: the first whose service and
 * characteristics a device has is used. Sources are in docs/BLE.md.
 */
{ "nus", "6e400001-b5a3-f393-e0a9-e50e24dcca9e", "6e400002-b5a3-f393-e0a9-e50e24dcca9e",
  "6e400003-b5a3-f393-e0a9-e50e24dcca9e", 0, "Nordic UART Service: bleconsole serve, nRF5x, Adafruit Bluefruit, many others" },
{ "airconsole", "0f1e4b13-16d2-4396-bf25-000000000000", "0f1e4b13-16d2-4396-bf25-000000000001",
  "0f1e4b13-16d2-4396-bf25-000000000001", BLE_TELNET | BLE_WRITE_RSP | BLE_CHUNK_20, "Get Console Airconsole (LE, 2.0, Mini, TS)" },
{ "microchip", "49535343-fe7d-4ae5-8fa9-9fafd205e455", "49535343-8841-43f4-a8d4-ecbe34729bb3",
  "49535343-1e4d-4bd9-ba61-23c647249616", 0, "Microchip/ISSC Transparent UART: RN4870/71, BM70/71" },
{ "hm10", "ffe0", "ffe1", "ffe1", 0, "HM-10, CC254x, JDY-08 and their clones (DSD TECH)" },
{ "jdy33", "ffe0", "ffe2", "ffe1", 0, "JDY-33" },
{ "feasycom", "fff0", "fff2", "fff1", 0, "Feasycom modules" },
{ "ublox", "2456e1b9-26e2-8f83-e744-f34f01e9d701", "2456e1b9-26e2-8f83-e744-f34f01e9d703",
  "2456e1b9-26e2-8f83-e744-f34f01e9d703", 0, "u-blox Serial Port Service, without credits" },
{ "laird", "569a1101-b87f-490c-92cb-11ba5ea5167c", "569a2001-b87f-490c-92cb-11ba5ea5167c",
  "569a2000-b87f-490c-92cb-11ba5ea5167c", 0, "Laird/Ezurio Virtual Serial Port" },
{ "ti", "f000c0e0-0451-4000-b000-000000000000", "f000c0e1-0451-4000-b000-000000000000",
  "f000c0e1-0451-4000-b000-000000000000", 0, "TI Serial Port Service (UART-BLE bridge)" },
{ "esp", "abf0", "abf1", "abf2", 0, "Espressif ble_spp_server example" },
