# App status

This page lists the iOS apps that have been tried with ioswine and how they behave on the first public release (internal build 092.5). All results come from one phone: a Xiaomi 12 Pro (Snapdragon 8 Gen 1, Adreno 730 GPU). Other phones have not been tested.

This is not a list of supported apps. Any arm64 iOS app bundle can be tried, and the launcher shows every bundle you stage. The table only covers the apps tested so far; an app that is missing has not been tried, and results vary by app.

Every app here is an unmodified App Store or open-source build, run from a decrypted `.app` bundle that the tester supplied. ioswine ships no apps.

## Status labels

| Label | Meaning |
|---|---|
| Works | The flows we tried behave like they do on an iPhone, apart from small visual differences. |
| Mostly works | Usable day to day, with known problems in some screens or features. |
| Partial | The app starts and some screens work, but a main feature does not. |
| Broken | The app cannot be used for its main purpose. |
| Not tested | Never run with ioswine. |

"Last checked" names the internal build of the most recent evidence. If it is older than 092.5, the app has not been retested on this release and its status may be better or worse now.

## Apps

| App | UI style | Status | Last checked | What works | Known problems |
|---|---|---|---|---|---|
| Aidoku 0.9-4 (manga reader) | SwiftUI and UIKit | Works | 092.5 | Smooth scrolling and navigation. Library, Browse and Settings, tab switching, the iOS keyboard, the Local Files source, reading a staged CBZ and turning pages by swiping, resuming at the saved page. First frame in about 1.6 s. | The in-app guide (a Safari sheet) does not show its page. Importing a file from the Android launcher is only partly verified. |
| AIDA64 2.01 (system info) | UIKit | Works | 092.5 | Main screens and device pages. Battery and storage readouts were fixed in this release. | None reported on 092.5. |
| Messenger | UIKit with Meta's own frameworks | Mostly works | 092.5 | Scrolling at about 60 fps by eye, the smoothest app so far. | On the previous build, screen transitions sometimes froze briefly. Not rechecked on 092.5. |
| Reddit 2026.48.1 | UIKit; WebKit for sign-in | Mostly works | 092.5 | The feed loads and scrolls fully and smoothly. First frame in about 3 s. | Returning from the sign-in page has spun forever on earlier builds; not retested. A crash when saving an image is fixed in this release's code but was not rechecked. Logs from 092.5 still show occasional long gaps between frames (one of about 250 ms). |
| OpenCode 1.0.2 | SwiftUI | Mostly works | 092.4a; starts on 092.5 | Pairing screen, "Enter a Server Manually" sheet opens and closes with its animation. | Needs your own OpenCode server. Pairing by QR code needs the camera, which is untested. |
| Feather 2.9.0 | SwiftUI and UIKit | Mostly works | 084; starts on 092.5 | Sources and Library tabs, repeated tab switching, adding a repository and opening it. | A Metal-related crash seen on 092.2 should be fixed by this release's Metal changes but has not been rechecked. Installing apps through Feather is not supported. |
| Telegram 13.5 | UIKit with Telegram's own UI framework, Metal; own network protocol | Partial | 091 to 092.4a; starts on 092.5 | Signed in, connects, shows the chat list and syncs live messages (091). | In a scripted run on 092.4a, tapping a chat did not open it, scrolling had long hitches, and the app crashed once during two minutes of scrolling. Not retested on 092.5. |
| YouTube 21.49.5 | UIKit with Google's own frameworks; own video player; WebKit for the consent page | Partial | 092.5 | Starts; the EU consent web view loads and search works with this release's WebKit fixes. | On 092.4a the home feed showed no thumbnails within 20 s. Feed scrolling is unverified. Video and audio playback are off by default in this release. |
| Yattee 1.5.1 | SwiftUI; mpv and OpenGL ES for video | Partial | 081 | Home, Settings and Browsing screens with live blur, scrolling, the keyboard, saved preferences. | On the phone, video was decoded and sound produced, but the player screen did not display. Picture and sound together have only passed in a PC test. Not retested on 092.5. |
| Speedtest 7.1.3 (Ookla) | UIKit with Lottie animations and a Metal map view | Partial | 092.5 | Interface, consent screen, menus, the GO button. | Never starts the download measurement: it stays on "Connecting". The connecting animation updates slowly. |
| DuckDuckGo 7.249.0 | UIKit and SwiftUI around WKWebView | Partial | 092.5 | Starts, home screen, keyboard; can run smoothly for a while. | Web pages can stay blank. The app can freeze after about two minutes. |
| Overcast | UIKit and SwiftUI | Partial | 092.5 | Starts; main screens draw at close to 60 fps (091 measurement). | Froze in its Settings pages. |
| Claude 1.261204.19 | SwiftUI and UIKit, Metal | Partial | 092.5 (one short run) | Starts and draws its first screens without crashing. | Sign-in is not verified. The app declares Apple App Attest, which ioswine cannot provide; whether sign-in needs it is not known. |
| ChatGPT 1.2026.328 | SwiftUI and UIKit, Metal | Partial | 092.2 | Starts and draws. | On 092.2 some Metal drawing failed ("Only one color attachment is supported"); this release adds multiple render targets but that has not been rechecked. Sign-in fails at an Apple DeviceCheck step. |
| Gemini | UIKit and SwiftUI, Metal | Partial | 091 | Starts and draws its first screen. | Not retested on 092.5. Google sign-in not verified. |
| Discord 357.0 | React Native (Hermes) with a WebKit captcha | Broken | 092.5 | The welcome screen draws and the JavaScript runtime starts. | The captcha web view at sign-in is always blank, so you cannot log in. Not being worked on right now. |
| Spotify | UIKit, Metal | Broken | 092.5 | Starts. | Exits after about 6 s with an uncaught exception (a nil object inserted into an array, inside CoreImage). |
| Spotube 5.1.2 | Flutter | Broken | 091 | Gets past startup after a loader fix for frameworks it loads at run time. | Exits without drawing anything. |
| Spotube 6.2.0 | Compose Multiplatform with Skia on Metal | Broken | 091 | Starts; Skia initializes. | White screen. |
| Instagram | | Not tested | | | Planned. |

## By app style

ioswine does not reimplement UIKit, SwiftUI or WebKit. Apple's own frameworks, taken from the IPSW you supply, run inside the app process. ioswine replaces the lowest system layer (the kernel interface and the system daemons the app talks to) and draws what Apple's frameworks produce. How well an app runs depends mostly on which of those paths it leans on.

### Native UIKit and SwiftUI apps run best

Apps built from standard UIKit and SwiftUI views (Aidoku, AIDA64, Reddit, Messenger, Feather, OpenCode) are drawn by Apple's real CoreAnimation layer tree. Each frame, ioswine reads that tree and redraws it on the GPU through a separate Vulkan helper process using the Mesa Turnip driver, then hands the finished buffer to Android's compositor. Blur, rounded corners, shadows, gradients and tab-bar vibrancy are drawn natively on the GPU.

When a layer uses an effect the GPU path does not support yet, that part of the screen is rendered on the CPU by Apple's QuartzCore and uploaded as an image. That keeps the screen correct but costs time, which is where most dropped frames come from (for example Speedtest's animation). The iOS 26 Liquid Glass look is turned off, so apps use the older, classic appearance.

### Web views are the weakest area

`WKWebView` does not run inside the app. WebKit starts separate WebContent and Networking helper processes, which ioswine launches as Linux processes and connects with its own cross-process Mach messaging. The GPU helper process that WebKit normally uses is not started; this release turns off the WebKit features that would ask for it. Pages often load and work, but some stay blank or stop updating. This affects Discord's captcha, DuckDuckGo, sign-in pages in several apps and Aidoku's guide.

### Networking

Most apps use Apple's `NSURLSession` and Network.framework unchanged. ioswine translates their socket, DNS and routing calls to Linux. Certificate checks are done by Apple's own `trustd` from the IPSW, running in a separate sandboxed process with its own user ID, so HTTPS uses the normal iOS trust rules. Apps with their own protocol over raw sockets can also work: Telegram's MTProto client connected and synced. Speedtest's measurement engine is a counterexample that still fails, and the cause is not yet known.

### Metal, OpenGL ES and other renderers

Metal calls go to a plugin that sends them to the same Vulkan helper, which compiles Metal shaders for the Adreno GPU. It covers what the tested apps have needed so far, but it is far from complete, and an unsupported call can lose a frame's drawing or crash the app. OpenGL ES goes to a separate helper. Apps that bring their own rendering engine on top of Metal (Flutter in Spotube 5, Compose Multiplatform with Skia in Spotube 6) do not draw anything yet. React Native (Discord) runs its JavaScript and draws native views.

### Things that cannot work

Some iOS features depend on Apple hardware or on Apple servers that verify the device: DeviceCheck, App Attest, iCloud and Apple Maps. ioswine cannot provide them. Apps that require them for sign-in stop at that step; ChatGPT is one. Push notifications are not implemented either.

### Sound and video

Sound output and hardware video decoding go through Android helpers (AAudio and MediaCodec). They are off by default in this release because playback has not been verified on the phone; Yattee's playback mode is the exception.

## How status was measured

- Every result on this page uses the GPU renderer on the Adreno 730. The CPU renderer, which phones without an Adreno GPU would use, is slower, has no UIKit animations and leaves sound, video and OpenGL ES off, so the same app will look and feel worse there.
- Hands-on use on the test phone: opening the app, scrolling, tapping through menus, typing. Most 092.5 entries above come from this. Frame rates described "by eye" were not measured with tools.
- Scripted runs on the same phone that launch an app, inject taps and swipes, save screenshots and record the time between displayed frames. These produced the measured numbers on this page (for example the Telegram and YouTube results on 092.4a).
- A short automated start check on 092.5 for Aidoku, Telegram, AIDA64, Feather, Overcast, OpenCode, DuckDuckGo and a network test app: each started, drew frames and did not crash.
- Host tests on a Linux PC, including runs under memory and undefined-behavior sanitizers, and runs of small probe apps under QEMU. These catch regressions but say nothing on their own about how a real app feels on a phone.

The table above records the last verified behavior for each tested app. Unlisted apps have not been tested for this release.
