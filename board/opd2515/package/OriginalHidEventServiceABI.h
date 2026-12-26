// SPDX-License-Identifier: BSD-2-Clause-Patent
// IOHIDEventService of IOHIDFamily as far as a subclass needs it: its virtual methods in vtable order and its instance
// size. IOHIDFamily's own header includes headers that DriverKit's interface generator writes, which the kernel build
// does not have. board/opd2515/scripts/hid-event-service-<build>.json holds the original vtable of the supported builds
// (26C5035r and 26C91); the driver build checks every slot of a subclass against it, by name and by pointer-authentication
// diversity, and binds the original methods.
#pragma once
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>

class IOHIDEvent;
class OSAction;
struct IOGBounds;
typedef uint32_t IOHIDEventType;
typedef uint32_t IOHIDBiometricEventType;

class IOHIDEventService : public IOService {
    OSDeclareDefaultStructors(IOHIDEventService)
    // Keyboard, pointing and consumer nubs, the client and nub locks, a reserved pointer, the ready flag, ExpansionData.
    void *_opaque[8];

protected:
    void free(void) APPLE_KEXT_OVERRIDE;
    bool handleOpen(IOService *client, IOOptionBits options, void *argument) APPLE_KEXT_OVERRIDE;
    void handleClose(IOService *client, IOOptionBits options) APPLE_KEXT_OVERRIDE;
    bool handleIsOpen(const IOService *client) const APPLE_KEXT_OVERRIDE;
    virtual bool handleStart(IOService *provider);
    virtual void handleStop(IOService *provider);
    virtual OSString *getTransport();
    virtual UInt32 getLocationID();
    virtual UInt32 getVendorID();
    virtual UInt32 getVendorIDSource();
    virtual UInt32 getProductID();
    virtual UInt32 getVersion();
    virtual UInt32 getCountryCode();
    virtual OSString *getManufacturer();
    virtual OSString *getProduct();
    virtual OSString *getSerialNumber();
    virtual OSArray *getReportElements();
    virtual IOReturn setElementValue(UInt32 usagePage, UInt32 usage, UInt32 value);
    virtual UInt32 getElementValue(UInt32 usagePage, UInt32 usage);
    virtual void dispatchKeyboardEvent(AbsoluteTime timeStamp, UInt32 usagePage, UInt32 usage, UInt32 value,
                                       IOOptionBits options = 0);
    virtual void dispatchRelativePointerEvent(AbsoluteTime timeStamp, SInt32 dx, SInt32 dy, UInt32 buttonState,
                                              IOOptionBits options = 0);
    virtual void dispatchAbsolutePointerEvent(AbsoluteTime timeStamp, SInt32 x, SInt32 y, IOGBounds *bounds,
                                              UInt32 buttonState, bool inRange, SInt32 tipPressure,
                                              SInt32 tipPressureMin, SInt32 tipPressureMax, IOOptionBits options = 0);
    virtual void dispatchScrollWheelEvent(AbsoluteTime timeStamp, SInt32 deltaAxis1, SInt32 deltaAxis2,
                                          SInt32 deltaAxis3, IOOptionBits options = 0);
    virtual void dispatchTabletPointerEvent(AbsoluteTime timeStamp, UInt32 transducerID, SInt32 x, SInt32 y, SInt32 z,
                                            IOGBounds *bounds, UInt32 buttonState, SInt32 tipPressure,
                                            SInt32 tipPressureMin, SInt32 tipPressureMax, SInt32 barrelPressure,
                                            SInt32 barrelPressureMin, SInt32 barrelPressureMax, SInt32 tiltX,
                                            SInt32 tiltY, UInt32 twist, IOOptionBits options = 0);
    virtual void dispatchTabletProximityEvent(AbsoluteTime timeStamp, UInt32 transducerID, bool inRange, bool invert,
                                              UInt32 vendorTransducerUniqueID = 0,
                                              UInt32 vendorTransducerSerialNumber = 0, IOOptionBits options = 0);

public:
    kern_return_t Dispatch(const IORPC rpc) APPLE_KEXT_OVERRIDE;
    bool init(OSDictionary *properties = nullptr) APPLE_KEXT_OVERRIDE;
    bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
    void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
    bool matchPropertyTable(OSDictionary *table, SInt32 *score) APPLE_KEXT_OVERRIDE;
    virtual IOReturn setSystemProperties(OSDictionary *properties);
    IOReturn setProperties(OSObject *properties) APPLE_KEXT_OVERRIDE;
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties,
                           IOUserClient **handler) APPLE_KEXT_OVERRIDE;
    void close(IOService *forClient, IOOptionBits options = 0) APPLE_KEXT_OVERRIDE;
    IOReturn message(UInt32 type, IOService *provider, void *argument) APPLE_KEXT_OVERRIDE;

protected:
    virtual OSArray *getDeviceUsagePairs();
    virtual UInt32 getReportInterval();
    virtual void dispatchMultiAxisPointerEvent(AbsoluteTime timeStamp, UInt32 buttonState, IOFixed x, IOFixed y,
                                               IOFixed z, IOFixed rX = 0, IOFixed rY = 0, IOFixed rZ = 0,
                                               IOOptionBits options = 0);
    virtual void dispatchDigitizerEvent(AbsoluteTime timeStamp, UInt32 transducerID, UInt32 type, bool inRange,
                                        UInt32 buttonState, IOFixed x, IOFixed y, IOFixed z = 0,
                                        IOFixed tipPressure = 0, IOFixed auxPressure = 0, IOFixed twist = 0,
                                        IOOptionBits options = 0);
    virtual void dispatchDigitizerEventWithTiltOrientation(AbsoluteTime timeStamp, UInt32 ID, UInt32 type, bool inRange,
                                                           UInt32 buttonState, IOFixed x, IOFixed y, IOFixed z = 0,
                                                           IOFixed tipPressure = 0, IOFixed auxPressure = 0,
                                                           IOFixed twist = 0, IOFixed tiltX = 0, IOFixed tiltY = 0,
                                                           IOOptionBits options = 0);
    virtual void dispatchDigitizerEventWithPolarOrientation(AbsoluteTime timeStamp, UInt32 transducerID, UInt32 type,
                                                            bool inRange, UInt32 buttonState, IOFixed x, IOFixed y,
                                                            IOFixed z = 0, IOFixed tipPressure = 0,
                                                            IOFixed tanPressure = 0, IOFixed twist = 0,
                                                            IOFixed altitude = 0, IOFixed azimuth = 0,
                                                            IOOptionBits options = 0);
    virtual void dispatchUnicodeEvent(AbsoluteTime timeStamp, UInt8 *payload, UInt32 length, UInt32 encoding,
                                      IOFixed quality, IOOptionBits options = 0);

public:
    typedef void (*Action)(OSObject *target, OSObject *sender, void *context, OSObject *event, IOOptionBits options);
    virtual bool open(IOService *client, IOOptionBits options, void *context, Action action);

protected:
    virtual void dispatchEvent(IOHIDEvent *event, IOOptionBits options = 0);
    virtual UInt32 getPrimaryUsagePage();
    virtual UInt32 getPrimaryUsage();

public:
    virtual IOHIDEvent *copyEvent(IOHIDEventType type, IOHIDEvent *matching = nullptr, IOOptionBits options = 0);

protected:
    virtual void dispatchStandardGameControllerEvent(AbsoluteTime timeStamp, IOFixed dpadUp, IOFixed dpadDown,
                                                     IOFixed dpadLeft, IOFixed dpadRight, IOFixed faceX,
                                                     IOFixed faceY, IOFixed faceA, IOFixed faceB, IOFixed shoulderL,
                                                     IOFixed shoulderR, IOOptionBits options = 0);
    virtual void dispatchExtendedGameControllerEvent(AbsoluteTime timeStamp, IOFixed dpadUp, IOFixed dpadDown,
                                                     IOFixed dpadLeft, IOFixed dpadRight, IOFixed faceX,
                                                     IOFixed faceY, IOFixed faceA, IOFixed faceB,
                                                     IOFixed shoulderL1, IOFixed shoulderR1, IOFixed shoulderL2,
                                                     IOFixed shoulderR2, IOFixed joystickX, IOFixed joystickY,
                                                     IOFixed joystickZ, IOFixed joystickRz, IOOptionBits options = 0);
    virtual void dispatchBiometricEvent(AbsoluteTime timeStamp, IOFixed level, IOHIDBiometricEventType eventType,
                                        IOOptionBits options = 0);
    virtual IOHIDEvent *copyEventForClient(OSObject *copySpec, IOOptionBits options, void *clientContext);
    virtual OSObject *copyPropertyForClient(const char *aKey, void *clientContext) const;
    virtual IOReturn setPropertiesForClient(OSObject *properties, void *clientContext);
    virtual bool openForClient(IOService *client, IOOptionBits options, OSDictionary *property, void **clientContext);
    virtual void closeForClient(IOService *client, void *context, IOOptionBits options = 0);
    virtual void dispatchExtendedGameControllerEventWithThumbstickButtons(
        AbsoluteTime timeStamp, IOFixed dpadUp, IOFixed dpadDown, IOFixed dpadLeft, IOFixed dpadRight, IOFixed faceX,
        IOFixed faceY, IOFixed faceA, IOFixed faceB, IOFixed shoulderL1, IOFixed shoulderR1, IOFixed shoulderL2,
        IOFixed shoulderR2, IOFixed joystickX, IOFixed joystickY, IOFixed joystickZ, IOFixed joystickRz,
        boolean_t thumbstickButtonLeft, boolean_t thumbstickButtonRight, IOOptionBits options = 0);
    virtual IOHIDEvent *copyMatchingEvent(OSDictionary *matching);
    virtual void dispatchScrollWheelEventWithFixed(AbsoluteTime timeStamp, IOFixed deltaAxis1, IOFixed deltaAxis2,
                                                   IOFixed deltaAxis3, IOOptionBits options = 0);
    virtual void dispatchKeyboardEvent(AbsoluteTime timeStamp, UInt32 usagePage, UInt32 usage, UInt32 value,
                                       UInt8 pressCount, UInt8 longPress, UInt8 clickSpeed, IOOptionBits options = 0);
    virtual void completeCopyEvent(OSAction *action, IOHIDEvent *event, uint64_t context);
    virtual void completeSetProperties(OSAction *action, IOReturn status, uint64_t context);
    virtual void completeSetLED(OSAction *action, IOReturn status, uint64_t context);
    virtual void dispatchExtendedGameControllerEventWithOptionalButtons(
        AbsoluteTime timeStamp, IOFixed dpadUp, IOFixed dpadDown, IOFixed dpadLeft, IOFixed dpadRight, IOFixed faceX,
        IOFixed faceY, IOFixed faceA, IOFixed faceB, IOFixed shoulderL1, IOFixed shoulderR1, IOFixed shoulderL2,
        IOFixed shoulderR2, IOFixed joystickX, IOFixed joystickY, IOFixed joystickZ, IOFixed joystickRz,
        boolean_t thumbstickButtonLeft, boolean_t thumbstickButtonRight, IOFixed buttonL4, IOFixed buttonR4,
        IOFixed buttonL5, IOFixed buttonR5, IOOptionBits options = 0);
    virtual void dispatchExtendedGameControllerEventWithOptionalBottomButtons(
        AbsoluteTime timeStamp, IOFixed dpadUp, IOFixed dpadDown, IOFixed dpadLeft, IOFixed dpadRight, IOFixed faceX,
        IOFixed faceY, IOFixed faceA, IOFixed faceB, IOFixed shoulderL1, IOFixed shoulderR1, IOFixed shoulderL2,
        IOFixed shoulderR2, IOFixed joystickX, IOFixed joystickY, IOFixed joystickZ, IOFixed joystickRz,
        boolean_t thumbstickButtonLeft, boolean_t thumbstickButtonRight, IOFixed buttonL4, IOFixed buttonR4,
        IOFixed buttonM1, IOFixed buttonM2, IOFixed buttonM3, IOFixed buttonM4, IOOptionBits options = 0);
    OSMetaClassDeclareReservedUnused(IOHIDEventService, 29);
    OSMetaClassDeclareReservedUnused(IOHIDEventService, 30);
    OSMetaClassDeclareReservedUnused(IOHIDEventService, 31);
};
static_assert(sizeof(IOHIDEventService) == 0xc8, "IOHIDEventService instance size of hid-event-service-<build>.json");

// IOHIDEvent of IOHIDFamily: only the factory the light sensor uses. The driver releases events as OSObjects.
class IOHIDEvent : public OSObject {
public:
    // A kIOHIDEventTypeAmbientLightSensor event; level is the illuminance in lux.
    static IOHIDEvent *ambientLightSensorEvent(UInt64 timeStamp, UInt32 level, UInt32 channel0 = 0, UInt32 channel1 = 0,
                                               UInt32 channel2 = 0, UInt32 channel3 = 0, IOOptionBits options = 0);
};
