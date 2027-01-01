<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# Settings and translations

## Where does a new setting go?

Give it one home in the app's settings. Their first page lists the categories, and each is
a page of its own: a class such as [HardwarePage](../app/src/dev/idroid/panel/HardwarePage.kt),
listed in `Pages` ([SettingsPage](../app/src/dev/idroid/panel/SettingsPage.kt)). Group by
what the person wants to do. Keep everyday controls first, advanced choices in a labelled
group below them and feedback within reach without enabling a developer mode.

Add a row to the `sections()` of the page it belongs to, beside its peers. The search finds
it from there, by its texts in any of the app's languages, by the page's and the group's
title, and by the row's `keywords`: other names that people look for it by.
A setting that iOS takes only as it boots also goes into `BootedSettings.now`.

| Page | Examples | When to show it |
| --- | --- | --- |
| Device (`device`) | Switch system, safe mode, watch charger, serial number, download connections, package manager (Irisin) and the password of its accounts, delete a system | All devices. Safe mode and the package manager only on iPhone, charger only on Watch |
| Display and graphics (`display`) | Interface size, Immersive, rendering quality, Dynamic Island, Lock Screen, brightness, refresh rate, performance overlay, advanced graphics | All devices. Size, Immersive, quality, Dynamic Island and the Lock Screen only on iPhone, Immersive only on a screen taller than 21:9, where it makes a difference. Driver choices only in builds carrying a bundled Mesa driver (Turnip or PanVK) |
| Navigation and input (`controls`) | Quick actions, floating button, picture in picture, Android bars, Home Screen touch boost, iPad zoom, Mac touch input | iPhone, iPad and Mac. Touch boost is experimental and only on iPhone. Check PiP support and the Android version for the respective controls |
| Apps and files (`apps`) | Install an IPA, install history, iDroid Assistant, clipboard, shared Android folder, extract Mac apps, Mac Downloads | iPhone, iPad, Mac and Apple TV. Clipboard only on iPhone. Mac only shows DMG extraction and Downloads. Apple TV only shows Install an IPA and install history |
| Hardware and permissions (`hardware`) | Camera, microphone, system sound effects, background playback, location permission, mobile signal, local network, battery optimization | All devices (battery optimization on all devices; camera, microphone, sound effects and mobile signal only on iPhone; background playback and location on iPhone and iPad; local network on Android 17+) |
| Language (`language`) | App language, guest system language | All devices. Guest language only on iPhone and iPad |
| Feedback and diagnostics (`support`) | Feedback, share logs, network check, rebuild app icons, repair permissions, developer diagnostics | All devices. Network check, rebuild app icons, repair permissions and app crash reports only on iPhone and iPad |
| About and updates (`about`) | Version, updates, beta builds, project links, licenses | All devices |

**Desktop on a computer** (Mac) and **Shut down all instances** stay on the first page.
A page with nothing to show for the running device says so in `available`. It is then left
out, also where the app was on it as the device changed.

- Prefer **Settings → category → control**. Reserve another page for a real task such
  as reading a license. A new top-level category needs a reason the existing ones do
  not fit. Hide empty groups. Check availability again on a shortcut or restored page.
- Shortcuts should open the same page or call the same handler. Keep saved names and
  preference keys independent of visible text. Back goes to the parent, then out of
  Settings. Check both system Back and the back button. Update help, issue templates
  and troubleshooting instructions when a path changes.
- A row is a title and its current value. Choose words that need no explanation, and
  leave out what goes without saying, a switch that does nothing on this device, and
  that a change waits for iOS to restart: the bar at the bottom says so when one does.
  What a person has to know goes, in a sentence or two, below the group (a `Section`'s
  `footer`; a row that needs its own is a group of its own) or beside the choice it is
  about (an `Option`'s `detail`, a menu's `note`). No information buttons. Keep warnings,
  consent and confirmations in the action itself.

On the **Language** page, **App language** offers the system default
and the translated languages listed in [AppLanguage](../app/src/dev/idroid/panel/AppLanguage.java);
it changes only this app's interface through wrapped contexts and leaves the guest's
preferences alone. On iOS, **Guest system language** defaults to **Follow Android**, which
passes Android's languages to `Locales.apply`; choosing a language there is the only way
to override the guest's language and region, at the next boot. `Locales.apply` also adds
the simple keyboards it names by language and region; Japanese and Chinese input methods
stay configured in iOS Settings.

The refresh rate, from the kit in [ui/Settings.kt](../app/src/dev/idroid/panel/ui/Settings.kt):

```kotlin
ChoiceItem(
    text(R.string.settings_refresh), text(refresh.label),
    { Gpu.RefreshMode.entries.map { Option(text(it.label), text(it.detail)) } }, refresh.ordinal,
) { Gpu.RefreshMode.entries[it].save(a); a.changed() }
```

The row shows the choice made and opens a menu of them, each with a line on what it is for.

## New text anywhere in the Android app

1. Add complete English messages to `app/res/values/`, preferably in the feature's
   XML file. Include dialog text, errors, accessibility descriptions and notification
   text. Use stable resource names. Keep protocol values, paths and diagnostic codes
   separate from the words the user reads.
2. Use `R.string`, `getString` with numbered arguments, or `getText` for styled text.
   Give translators whole sentences so they can move arguments. Avoid branching on
   language or joining translated fragments in Java.
3. Add reviewed translations where available. Android [selects resources](https://developer.android.com/guide/topics/resources/localization)
   for the user's language preferences and falls back to the default text when no
   translation matches. A new resource becomes available to every locale immediately.
   Missing translations still need people to write them.

## Contribute a language

Run `python3 scripts/check-translations.py --missing values-es` for a list of source
files and keys, even before the Spanish directory exists. Follow the same steps for
another locale, e.g. `values-fr`, `values-pt-rBR` or `values-b+zh+Hant`.

For example, a translation of the clipboard's title goes in
`app/res/values-es/clipboard.xml`.

```xml
<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
<resources>
    <string name="clip_title">Portapapeles</string>
</resources>
```

- Keep the keys, formatting arguments, markup and array order. A numbered argument
  can move. A literal percent sign in formatted text is `%%`. Preserve device names
  such as `iPhone` and `iOS` where [Device.words](../app/src/dev/idroid/panel/Device.java)
  substitutes the selected device. Omit untranslated keys. Avoid copying English
  placeholders into new locales just to reach full coverage.
- A translation-only PR can cover one feature. Include the locale, tested screens
  and remaining gaps. Follow the [sign-off rules](../CONTRIBUTING.md#sign-off-developer-certificate-of-origin).
- Add a reviewed language to `AppLanguage.TAGS` and its native name to
  `AppLanguage.NATIVE_NAMES` when it should appear in Settings → Language. Offered
  languages should have a complete translation. Check the proposed locale with
  `--require-complete` before adding it to the picker. This
  project uses `AppLanguage` rather than a manifest locale config. Keep the Android UI language separate from the system
  preferences passed to the guest by `Locales.apply` and `fwprep locale`: App language
  changes only the app, while the separate Guest system language row defaults to
  Follow Android and is the explicit guest override.

## The website

A page in `site/` holds its English and its Chinese. Other languages have some of the
pages, made from the English ones with the translations in `site/_lang/`: Russian has
the home page, the download page and the install guide (`site/_lang/ru.txt`, pairs of an
`en:` and a `ru:` line).

- Change English in `site/` freely. A text whose English changed is shown in English in
  the other language until its entry is updated. `scripts/build-site.py` names every text
  without a translation and every entry no page uses any more.
- A translation keeps the tags and links of its English. Use the app's words for the
  app's own buttons and settings (`app/res/values-ru/`).
- To translate another page, add its path to `CATALOGS` in `scripts/build-site.py`, build,
  and translate the texts the build names.
- To add a language, add it to `CATALOGS` and the tables beside it, to `day` (how a date
  is written) and as `site/_lang/LANGUAGE.txt`. Look at the pages on a narrow phone too.

## Checks

```sh
python3 scripts/check-translations.py
python3 tests/android/test_translations.py
# Optional: require full coverage for a particular locale (here, Simplified Chinese).
python3 scripts/check-translations.py --require-complete values-zh
```

The Test workflow checks `string` and `string-array` resources in the default and
language-only directories. It rejects empty text, duplicates, translations without a matching
default, translations of non-translatable keys, incompatible format arguments and
array length changes. Use simple conversions like `%1$s` and `%2$d`. Extend the check
and its tests before introducing flags, field widths or precision. Mark plain text
that looks like a format string with `formatted="false"`. Missing translations only fail
with `--require-complete`. This counts keys present in each named directory, before fallback.

Review placement and wording separately. Test the applicable device types and one
unsupported case. Check a long translation, large text, screen reader focus and, for
right-to-left languages, direction and button order. Search for the setting. Try a
missing translation and a language change. Verify that changing App language leaves
guest preferences alone, and that changing Guest system language takes effect on the
guest at the next boot.
