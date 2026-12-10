/* No Apple headers or implementation. Produces real ObjC ABI class, protocol,
 * selector, +load and import records for the host and guest checks. */
@interface NSObject @end
@protocol IOSWineProbeProtocol
- (int)loaderProbeValue;
@end
@interface IOSWineProbeDevice : NSObject <IOSWineProbeProtocol> @end
int probeLoaded;
int probeValue = 73;
int *probeRebase = &probeValue;
@implementation IOSWineProbeDevice
+ (void)load { probeLoaded++; }
- (int)loaderProbeValue { return *probeRebase; }
@end
SEL probeSelector(void) { return @selector(loaderProbeValue); }
