#ifndef SERIALTYPES_H
#define SERIALTYPES_H

#include <QtGlobal>

// ---------------------------------------------------------------------------
// Platform-neutral serial-port option enums.
//
// On desktop these mirror QSerialPort's enums 1:1 (same numeric values), so a
// plain static_cast is enough when handing them to QSerialPort. Android has no
// QtSerialPort backend at all, so the app carries its own USB-Host based
// implementation (see src/android/androidusbserial.*) and needs these values
// independent of Qt's module.
// ---------------------------------------------------------------------------
namespace TpSerial {

enum DataBits {
    Data5 = 5,
    Data6 = 6,
    Data7 = 7,
    Data8 = 8
};

enum Parity {
    NoParity    = 0,
    EvenParity  = 2,
    OddParity   = 3,
    SpaceParity = 4,
    MarkParity  = 5
};

enum StopBits {
    OneStop        = 1,
    TwoStop        = 2,
    OneAndHalfStop = 3
};

enum FlowControl {
    NoFlowControl   = 0,
    HardwareControl = 1,
    SoftwareControl = 2
};

} // namespace TpSerial

#endif // SERIALTYPES_H
