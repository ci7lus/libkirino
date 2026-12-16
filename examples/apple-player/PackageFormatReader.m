// SPDX-License-Identifier: MPL-2.0
#import <KirinoMediaReader/KirinoMediaReader.h>
#import <MediaExtension/MEError.h>

@interface KirinoFormatReaderExtension : NSObject <MEFormatReaderExtension>
@end
@implementation KirinoFormatReaderExtension

- (id<MEFormatReader>)formatReaderWithByteSource:(MEByteSource *)source
                                         options:(MEFormatReaderInstantiationOptions *)options
                                           error:(NSError **)error {
  NSDictionary *attributes =
      [NSBundle.mainBundle objectForInfoDictionaryKey:@"EXAppExtensionAttributes"];
  NSString *suffix = source.fileName.pathExtension.lowercaseString;
  if (!suffix.length || ![attributes[@"MTFileNameExtensionArray"] containsObject:suffix]) {
    if (error)
      *error = [NSError errorWithDomain:MediaExtensionErrorDomain
                                   code:MEErrorUnsupportedFeature
                               userInfo:nil];
    return nil;
  }
  // The Quick Look preview uses a private .kirinoql link for transport streams.
  KirinoMediaReaderFormat format = [suffix isEqualToString:@"mmts"]
                                       ? KirinoMediaReaderFormatMMT
                                       : KirinoMediaReaderFormatTransportStream;
  return KirinoCreateMediaReader(source, format, error);
}

@end
