#import "PastedAPI.h"

/* public.url representation on 23G90; IWPB itself carries only UTF-8. */
NSData *pastedURLArchive(NSData *utf8);
NSData *pastedHTTPTextFromArchive(NSData *archive);
