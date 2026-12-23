/*
 * The class src/eagl.c puts itself behind. In 16.5 QuartzCore brings OpenGLES.framework into the window server, and
 * its EAGLContext is there; in 18.7.8 nothing does, and this one is instead: the methods CoreAnimation calls, with the
 * types they have there, all of them replaced by src/eagl.c when this library is loaded (install()).
 */
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurfaceRef.h>

@interface EAGLContext : NSObject
@end

@implementation EAGLContext
- (instancetype)initWithAPI:(NSUInteger)api { return [self initWithAPI:api properties:nil]; }
- (instancetype)initWithAPI:(NSUInteger)api properties:(NSDictionary *)properties { return nil; }
- (NSUInteger)API { return 0; }
- (id)sharegroup { return nil; }
- (NSUInteger)setParameter:(uint32_t)parameter to:(int *)value { return 0; }
- (void *)getMacroContextPrivate { return NULL; }
- (BOOL)texImageIOSurface:(IOSurfaceRef)surface target:(NSUInteger)target internalFormat:(NSUInteger)internal width:(uint32_t)width
    height:(uint32_t)height format:(NSUInteger)format type:(NSUInteger)type plane:(uint32_t)plane invert:(BOOL)invert { return NO; }
- (BOOL)attachImage:(NSUInteger)image toCoreSurface:(IOSurfaceRef)surface invertedRender:(BOOL)inverted { return NO; }
@end
