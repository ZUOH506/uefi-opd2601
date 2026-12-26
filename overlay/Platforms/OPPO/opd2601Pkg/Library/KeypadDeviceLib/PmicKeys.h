#pragma once
VOID OpdPmicKeysInitialize (CONST VOID *Fdt);
EFI_STATUS OpdPmicKeysPoll (UINT64 Now, UINT8 *Raw);
