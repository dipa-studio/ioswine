/* Include after the SDK or ProbeAPI.h. No change to the readable mode unless requested. */
@interface PacedRun : NSObject
+ (BOOL)requested;
- (void)startOnLayer:(CAMetalLayer *)layer queue:(id<MTLCommandQueue>)queue
            pipeline:(id<MTLRenderPipelineState>)pipeline;
- (void)viewDisappeared;
@end
