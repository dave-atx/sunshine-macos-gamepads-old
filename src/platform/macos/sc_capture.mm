/**
 * @file src/platform/macos/sc_capture.mm
 * @brief ScreenCaptureKit-based display capture implementation.
 */
#import "sc_capture.h"

// local includes
#include "src/logging.h"

using namespace std::literals;

/**
 * @brief Describe an NSError for logging.
 *
 * @param error Error to describe, or nil.
 * @return UTF-8 description of the error.
 */
static const char *error_description(NSError *error) {
  return error && error.localizedDescription ? error.localizedDescription.UTF8String : "unknown error";
}

static SCShareableContent *copyShareableContent(void) {
  __block SCShareableContent *shareableContent = nil;
  dispatch_semaphore_t semaphore = dispatch_semaphore_create(0);

  [SCShareableContent getShareableContentWithCompletionHandler:^(SCShareableContent *content, NSError *content_error) {
    if (content_error) {
      BOOST_LOG(error) << "SCCapture failed to get shareable content: "sv << error_description(content_error);
    } else {
      shareableContent = [content retain];
    }

    dispatch_semaphore_signal(semaphore);
  }];

  dispatch_semaphore_wait(semaphore, DISPATCH_TIME_FOREVER);
  dispatch_release(semaphore);

  return shareableContent;
}

/**
 * @brief The windows macOS draws its privacy indicator in (the purple screen/audio-recording dot,
 *        titled "StatusIndicator", owned by WindowServer), so the stream doesn't show it.
 * @param content Shareable content to search, or nil.
 * @return Autoreleased array of windows to exclude; empty when there are none.
 */
static NSArray<SCWindow *> *privacyIndicatorWindows(SCShareableContent *content) {
  NSMutableArray<SCWindow *> *windows = [NSMutableArray array];
  for (SCWindow *window in content.windows) {
    if ([window.title isEqualToString:@"StatusIndicator"] && window.owningApplication.bundleIdentifier.length == 0) {
      [windows addObject:window];
    }
  }
  return windows;
}

static BOOL applicationMatches(SCRunningApplication *app, NSArray<NSString *> *names) {
  for (NSString *name in names) {
    if ([app.applicationName caseInsensitiveCompare:name] == NSOrderedSame ||
        (app.bundleIdentifier.length > 0 && [app.bundleIdentifier caseInsensitiveCompare:name] == NSOrderedSame)) {
      return YES;
    }
  }
  return NO;
}

/**
 * @brief Build the content filter for a display.
 *
 * With no application names, the whole display minus the privacy indicator. Otherwise only windows of
 * the matching applications (the indicator belongs to WindowServer, so it is left out as well).
 *
 * @param display Display to capture.
 * @param content Fresh shareable content.
 * @param names Application names or bundle ids to include; nil or empty for the whole display.
 * @param signature Out: a description of what the filter selects, to detect changes. May be NULL.
 * @return Autoreleased filter.
 */
static SCContentFilter *makeContentFilter(SCDisplay *display, SCShareableContent *content, NSArray<NSString *> *names, NSString **signature) {
  if (names.count == 0) {
    NSArray<SCWindow *> *excluded = privacyIndicatorWindows(content);
    if (signature) {
      NSMutableArray<NSString *> *ids = [NSMutableArray array];
      for (SCWindow *window in excluded) {
        [ids addObject:[NSString stringWithFormat:@"%u", window.windowID]];
      }
      *signature = [@"exclude:" stringByAppendingString:[ids componentsJoinedByString:@","]];
    }
    return [[[SCContentFilter alloc] initWithDisplay:display excludingWindows:excluded] autorelease];
  }

  NSMutableArray<SCRunningApplication *> *apps = [NSMutableArray array];
  NSMutableArray<NSNumber *> *pids = [NSMutableArray array];
  for (SCRunningApplication *app in content.applications) {
    if (applicationMatches(app, names)) {
      [apps addObject:app];
      [pids addObject:@(app.processID)];
    }
  }
  if (signature) {
    [pids sortUsingSelector:@selector(compare:)];
    *signature = [@"include:" stringByAppendingString:[pids componentsJoinedByString:@","]];
  }
  return [[[SCContentFilter alloc] initWithDisplay:display includingApplications:apps exceptingWindows:@[]] autorelease];
}

static BOOL isUsableImageSampleBuffer(CMSampleBufferRef sampleBuffer) {
  return sampleBuffer && CMSampleBufferIsValid(sampleBuffer) && CMSampleBufferGetImageBuffer(sampleBuffer);
}

API_AVAILABLE(macos(14.0))
@implementation SCCapture

+ (BOOL)isAvailable {
  if (@available(macOS 14.0, *)) {
    return YES;
  }
  return NO;
}

+ (NSArray<NSDictionary *> *)displayNames {
  CGDirectDisplayID displays[kMaxDisplays];
  uint32_t count;
  if (CGGetActiveDisplayList(kMaxDisplays, displays, &count) != kCGErrorSuccess) {
    return [NSArray array];
  }

  NSMutableArray *result = [NSMutableArray array];

  for (uint32_t i = 0; i < count; i++) {
    [result addObject:@{
      @"id": [NSNumber numberWithUnsignedInt:displays[i]],
      @"name": [NSString stringWithFormat:@"%d", displays[i]],
      @"displayName": [self getDisplayName:displays[i]] ?: @"Unknown Display",
    }];
  }

  return [NSArray arrayWithArray:result];
}

+ (NSString *)getDisplayName:(CGDirectDisplayID)displayID {
  for (NSScreen *screen in [NSScreen screens]) {
    if ([screen.deviceDescription[@"NSScreenNumber"] isEqualToNumber:[NSNumber numberWithUnsignedInt:displayID]]) {
      return screen.localizedName;
    }
  }

  return nil;
}

- (instancetype)initWithDisplay:(CGDirectDisplayID)displayID
                      frameRate:(int)frameRate {
  self = [super init];
  if (self) {
    CGDisplayModeRef mode = CGDisplayCopyDisplayMode(displayID);

    self.displayID = displayID;
    self.frameRate = frameRate;
    self.pixelFormat = kCVPixelFormatType_32BGRA;

    if (mode) {
      self.frameWidth = (int) CGDisplayModeGetPixelWidth(mode);
      self.frameHeight = (int) CGDisplayModeGetPixelHeight(mode);
      CFRelease(mode);
    } else {
      self.frameWidth = (int) CGDisplayPixelsWide(displayID);
      self.frameHeight = (int) CGDisplayPixelsHigh(displayID);
    }

    SCShareableContent *content = copyShareableContent();
    if (!content) {
      [self release];
      return nil;
    }

    self.shareableContent = content;
    [content release];
  }

  return self;
}

- (void)dealloc {
  [self stopCapture];
  self.shareableContent = nil;
  self.captureApplicationNames = nil;

  [super dealloc];
}

- (void)setFrameWidth:(int)frameWidth frameHeight:(int)frameHeight {
  BOOL changed = (self.frameWidth != frameWidth || self.frameHeight != frameHeight);

  self.frameWidth = frameWidth;
  self.frameHeight = frameHeight;

  // The capture stream is created from these ivars at captureVideo time, but
  // the encoder negotiates the client's resolution afterwards, from
  // init_encoder(). Updating the ivars alone therefore changes nothing: the
  // running SCStream keeps delivering its original size, the encoder rejects
  // every frame as a size mismatch, and the client receives no video at all
  // while Sunshine floods the log with "captured frame is WxH but the session
  // expects AxB".
  //
  // Push the new size into the live stream configuration as well. Apple supports
  // reconfiguring a running stream through updateConfiguration, which keeps the
  // capture session (and its permission state) intact.
  if (changed) {
    SCStream *stream = nil;
    SCStreamConfiguration *config = nil;

    @synchronized(self) {
      stream = [self.stream retain];
      config = [self.streamConfiguration copy];
    }

    if (stream && config) {
      config.width = frameWidth;
      config.height = frameHeight;

      [stream updateConfiguration:config completionHandler:^(NSError *update_error) {
        // Not named `error`: Boost.Log treats that as a severity keyword.
        if (update_error) {
          BOOST_LOG(error) << "SCCapture failed to apply "sv << frameWidth << 'x' << frameHeight
                           << " to the running stream: "sv << error_description(update_error);
        } else {
          BOOST_LOG(info) << "SCCapture renegotiated running stream to "sv << frameWidth << 'x' << frameHeight;
        }
      }];
    }

    [config release];
    [stream release];
  }
}

- (SCDisplay *)findDisplayWithID:(CGDirectDisplayID)displayID {
  for (SCDisplay *display in self.shareableContent.displays) {
    if (display.displayID == displayID) {
      return display;
    }
  }

  return nil;
}

- (SCDisplay *)findDisplayWithIDRetrying:(CGDirectDisplayID)displayID {
  SCDisplay *display = [self findDisplayWithID:displayID];
  if (display) {
    return display;
  }

  for (int attempt = 1; attempt <= 3; attempt++) {
    BOOST_LOG(warning) << "SCCapture display "sv << displayID << " not found in SCShareableContent, refreshing (attempt "sv << attempt << "/3)"sv;
    [NSThread sleepForTimeInterval:1.0];

    SCShareableContent *content = copyShareableContent();
    if (!content) {
      continue;
    }

    self.shareableContent = content;
    [content release];

    display = [self findDisplayWithID:displayID];
    if (display) {
      BOOST_LOG(info) << "SCCapture found display "sv << displayID << " after refresh"sv;
      return display;
    }
  }

  return nil;
}

- (void)releaseCaptureSignals {
  if (self.frameSignal) {
    dispatch_semaphore_signal(self.frameSignal);
    dispatch_release(self.frameSignal);
    self.frameSignal = NULL;
  }

  if (self.captureSignal) {
    dispatch_semaphore_signal(self.captureSignal);
    dispatch_release(self.captureSignal);
    self.captureSignal = NULL;
  }
}

- (void)clearLatestSampleBuffer {
  if (self.latestSampleBuffer) {
    CFRelease(self.latestSampleBuffer);
    self.latestSampleBuffer = NULL;
  }
}

- (void)storeSampleBuffer:(CMSampleBufferRef)sampleBuffer {
  @synchronized(self) {
    if (self.stopping) {
      return;
    }

    BOOL shouldSignal = self.latestSampleBuffer == NULL;

    [self clearLatestSampleBuffer];
    self.latestSampleBuffer = (CMSampleBufferRef) CFRetain(sampleBuffer);

    if (shouldSignal && self.frameSignal) {
      dispatch_semaphore_signal(self.frameSignal);
    }
  }
}

/**
 * @brief Create and start a capture stream for the current filter and configuration.
 *
 * @return Started stream (retained), or nil on failure.
 */
- (SCStream *)startConfiguredStream {
  SCStream *stream = [[SCStream alloc] initWithFilter:self.contentFilter configuration:self.streamConfiguration delegate:self];
  NSError *output_error = nil;
  if (!stream || ![stream addStreamOutput:self type:SCStreamOutputTypeScreen sampleHandlerQueue:nil error:&output_error]) {
    BOOST_LOG(error) << "SCCapture failed to create stream output: "sv << error_description(output_error);
    [stream release];
    return nil;
  }

  __block NSError *start_error = nil;
  dispatch_semaphore_t started = dispatch_semaphore_create(0);
  [stream startCaptureWithCompletionHandler:^(NSError *completion_error) {
    start_error = [completion_error retain];
    dispatch_semaphore_signal(started);
  }];
  dispatch_semaphore_wait(started, DISPATCH_TIME_FOREVER);
  dispatch_release(started);

  if (start_error) {
    BOOST_LOG(error) << "SCCapture failed to start capture stream: "sv << error_description(start_error);
    [start_error release];
    [stream release];
    return nil;
  }

  return stream;
}

- (dispatch_semaphore_t)captureVideo {
  dispatch_semaphore_t capture_signal = nil;

  @synchronized(self) {
    [self clearLatestSampleBuffer];
    [self releaseCaptureSignals];

    self.stopping = NO;
    self.streamFailed = NO;
    self.captureSignal = dispatch_semaphore_create(0);
    self.frameSignal = dispatch_semaphore_create(0);

    SCDisplay *display = [self findDisplayWithIDRetrying:self.displayID];
    if (!display) {
      BOOST_LOG(error) << "SCCapture display not found after retries: "sv << self.displayID;
      [self releaseCaptureSignals];
      return nil;
    }

    // Fresh content so indicator windows and apps started since the last lookup are current.
    SCShareableContent *content = copyShareableContent();
    NSString *signature = nil;
    self.contentFilter = makeContentFilter(display, content, self.captureApplicationNames, &signature);
    self.filterSignature = signature;
    [content release];
    if (self.captureApplicationNames.count > 0) {
      BOOST_LOG(info) << "SCCapture showing only windows of: "sv << [self.captureApplicationNames componentsJoinedByString:@", "].UTF8String
                      << " ("sv << signature.UTF8String << ')';
    }

    SCStreamConfiguration *config = [[SCStreamConfiguration alloc] init];
    config.width = self.frameWidth;
    config.height = self.frameHeight;
    config.pixelFormat = self.pixelFormat;
    config.showsCursor = YES;
    config.captureResolution = SCCaptureResolutionBest;
    config.preservesAspectRatio = YES;
    // Slightly below the target interval: an interval of exactly 1/fps beats against
    // WindowServer's delivery clock and suppresses frames that arrive marginally early.
    const int fps = MAX(self.frameRate, 1);
    config.minimumFrameInterval = CMTimeMake(9, fps * 10);
    // Request the documented maximum explicitly (the default has varied across macOS
    // releases). WindowServer only delivers while it has a free surface, so the pipeline
    // must keep the number of sample buffers it holds at once (latest-wins slot, image in
    // flight, encoder reference) well below this, or delivery stalls until one is returned.
    config.queueDepth = 8;
    self.streamConfiguration = config;
    [config release];

    capture_signal = self.captureSignal;
  }

  // Start the stream outside the lock: delivery callbacks synchronize on self.
  SCStream *stream = [self startConfiguredStream];

  // Apple documents only BGRA, l10r, 420v and 420f for SCStreamConfiguration.pixelFormat;
  // 10-bit sessions request the undocumented (but in practice accepted) x420. If the
  // runtime rejects it, retry with 8-bit 420v: VideoToolbox accepts 8-bit input into a
  // Main10 encode session, so the negotiated stream survives with 8-bit-sourced content.
  if (!stream && self.pixelFormat == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange) {
    BOOST_LOG(warning) << "SCCapture 10-bit capture format was rejected, falling back to 8-bit capture"sv;
    @synchronized(self) {
      self.pixelFormat = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
      self.streamConfiguration.pixelFormat = self.pixelFormat;
    }
    stream = [self startConfiguredStream];
  }

  if (!stream) {
    @synchronized(self) {
      [self releaseCaptureSignals];
    }
    return nil;
  }

  self.stream = stream;
  [stream release];

  BOOST_LOG(info) << "SCCapture stream configured: "sv << self.frameWidth << 'x' << self.frameHeight << " @ "sv << self.frameRate << " fps"sv;

  // Starting the capture is what makes macOS show its recording indicator, so its windows may only
  // exist now; and with captureApplicationNames, the apps usually start after the stream. Rebuild the
  // filter every 2 s and apply it when it selects something different.
  [self scheduleFilterRefreshForStream:stream];

  return capture_signal;
}

- (void)scheduleFilterRefreshForStream:(SCStream *)stream {
  CGDirectDisplayID displayID = self.displayID;
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC), dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
    SCStream *current = nil;
    @synchronized(self) {
      if (self.stopping || self.stream != stream) {
        return;
      }
      current = [self.stream retain];
    }
    SCShareableContent *content = copyShareableContent();
    SCDisplay *display = nil;
    for (SCDisplay *candidate in content.displays) {
      if (candidate.displayID == displayID) {
        display = candidate;
        break;
      }
    }
    if (display) {
      NSString *signature = nil;
      SCContentFilter *filter = makeContentFilter(display, content, self.captureApplicationNames, &signature);
      if (![signature isEqualToString:self.filterSignature]) {
        self.filterSignature = signature;
        std::string description {signature.UTF8String};
        [current updateContentFilter:filter completionHandler:^(NSError *update_error) {
          if (update_error) {
            BOOST_LOG(warning) << "SCCapture could not update the content filter ("sv << description << "): "sv << error_description(update_error);
          } else {
            BOOST_LOG(info) << "SCCapture content filter updated: "sv << description;
          }
        }];
      }
    }
    [content release];
    [current release];
    [self scheduleFilterRefreshForStream:stream];
  });
}

- (CMSampleBufferRef)copyLatestSampleBuffer {
  @synchronized(self) {
    CMSampleBufferRef sampleBuffer = self.latestSampleBuffer;
    self.latestSampleBuffer = NULL;
    return sampleBuffer;
  }
}

- (void)stream:(SCStream *)stream didOutputSampleBuffer:(CMSampleBufferRef)sampleBuffer ofType:(SCStreamOutputType)type {
  if (type != SCStreamOutputTypeScreen) {
    return;
  }

  // No SCFrameStatus filtering: any sample buffer carrying pixels is a real update.
  if (!isUsableImageSampleBuffer(sampleBuffer)) {
    return;
  }

  [self storeSampleBuffer:sampleBuffer];
}

- (void)stream:(SCStream *)stream didStopWithError:(NSError *)stop_error {
  @synchronized(self) {
    if (self.stopping) {
      return;
    }

    BOOST_LOG(error) << "SCCapture stream stopped: "sv << error_description(stop_error);
    self.streamFailed = YES;

    // Wake the capture loop so the pipeline tears down and reinitializes.
    if (self.frameSignal) {
      dispatch_semaphore_signal(self.frameSignal);
    }
    if (self.captureSignal) {
      dispatch_semaphore_signal(self.captureSignal);
    }
  }
}

- (void)stopCapture {
  SCStream *stream = nil;

  @synchronized(self) {
    self.stopping = YES;

    stream = [self.stream retain];
    self.stream = nil;
    self.contentFilter = nil;
    self.filterSignature = nil;
    self.streamConfiguration = nil;

    [self clearLatestSampleBuffer];
    [self releaseCaptureSignals];
  }

  if (stream) {
    [stream stopCaptureWithCompletionHandler:^(NSError *stop_error) {}];
    [stream release];
  }
}

@end
