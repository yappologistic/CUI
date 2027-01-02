/* A held key repeats in text on macOS: the app asks for that instead of the system's menu of accents,
 * which comes up for letters. A choice of the user comes first. */
#include <cui/cui.h>
#include <cui/cui_app.h>
#import <Cocoa/Cocoa.h>
#include <stdio.h>

static int g_checks, g_failed;
#define CHECK(c) do { g_checks++; if (!(c)) { g_failed++; printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static NSString *const key = @"ApplePressAndHoldEnabled";

int main(void) {
    @autoreleasepool {
        NSUserDefaults *defaults = NSUserDefaults.standardUserDefaults;
        bool chosen = [defaults objectForKey:key] != nil;   /* on this Mac, for all apps */
        NSString *name = NSBundle.mainBundle.bundleIdentifier ?: NSProcessInfo.processInfo.processName;
        id saved = [defaults persistentDomainForName:name][key];
        [defaults setVolatileDomain:@{ key: @YES } forName:NSArgumentDomain];   /* as with -ApplePressAndHoldEnabled YES */
        cui_app *app = cui_app_create(&(cui_app_desc){ .title = "Held key", .width = 400, .height = 300, .hidden = true });
        CHECK(app != NULL);
        if (!app) return 1;
        CHECK([defaults boolForKey:key]);
        id now = [defaults persistentDomainForName:name][key];
        CHECK(now == saved || [now isEqual:saved]);   /* nothing is written for the app */
        CHECK([[defaults volatileDomainForName:NSRegistrationDomain][key] isEqual:@NO]);
        [defaults setVolatileDomain:@{} forName:NSArgumentDomain];
        if (!chosen) CHECK([defaults objectForKey:key] && ![defaults boolForKey:key]);
        cui_app_destroy(app);
    }
    printf("%d checks, %d failed\n", g_checks, g_failed);
    return g_failed != 0;
}
