// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Local first run, blank tabs and no promoted content. These are defaults.
// Users retain control through Firefox settings and about:config.
// TVVT supplies window controls in the user's frame style. GTK's default
// decoration layout can expose only a close button on this desktop.
pref("browser.tabs.inTitlebar", 0);
pref("browser.aboutwelcome.enabled", false);
pref("browser.shell.checkDefaultBrowser", false);
pref("browser.startup.firstrunSkipsHomepage", true);
pref("browser.startup.homepage_override.mstone", "ignore");
pref("browser.startup.homepage", "about:blank");
pref("browser.startup.page", 0);
pref("browser.newtabpage.enabled", false);
pref("browser.newtabpage.activity-stream.feeds.topsites", false);
pref("browser.newtabpage.activity-stream.showSponsored", false);
pref("browser.newtabpage.activity-stream.showSponsoredTopSites", false);
pref("browser.urlbar.suggest.quicksuggest.sponsored", false);
pref("browser.urlbar.suggest.quicksuggest.nonsponsored", false);
pref("browser.urlbar.suggest.searches", false);
pref("browser.search.suggest.enabled", false);
pref("browser.region.network.url", "");
pref("geo.provider.network.url", "");

// Use network-srv by default, including per-suffix DoH, local DNSSEC and
// per-link routing. This is a preference, not a lock. Selecting Firefox's
// own HTTPS resolver sends those queries outside the system DNS policy.
// Minimize speculative traffic. Don't disable certificate checks, Safe
// Browsing, remote security settings or signed extension updates.
pref("network.trr.mode", 5);
pref("network.dns.disablePrefetch", true);
pref("network.prefetch-next", false);
pref("network.predictor.enabled", false);
pref("network.http.speculative-parallel-limit", 0);
pref("network.captive-portal-service.enabled", false);
pref("network.connectivity-service.enabled", false);
pref("privacy.trackingprotection.enabled", true);
pref("privacy.globalprivacycontrol.enabled", true);
pref("xpinstall.signatures.required", true);
pref("extensions.installDistroAddons", true);
pref("extensions.getAddons.showPane", false);
pref("extensions.htmlaboutaddons.recommendations.enabled", false);

// No telemetry, experiments, marketing attribution or usage pings.
pref("app.normandy.enabled", false);
pref("app.shield.optoutstudies.enabled", false);
pref("datareporting.healthreport.uploadEnabled", false);
pref("datareporting.policy.dataSubmissionEnabled", false);
pref("toolkit.telemetry.enabled", false);
pref("toolkit.telemetry.unified", false);
pref("toolkit.telemetry.archive.enabled", false);
pref("toolkit.telemetry.server", "");
pref("browser.discovery.enabled", false);
pref("browser.crashReports.unsubmittedCheck.autoSubmit2", false);
pref("browser.ping-centre.telemetry", false);
pref("browser.newtabpage.activity-stream.telemetry", false);
pref("browser.newtabpage.activity-stream.asrouter.userprefs.cfr.addons", false);
pref("browser.newtabpage.activity-stream.asrouter.userprefs.cfr.features", false);

// The native Mesa package exports EGL and GLES. Let Gecko try an actual
// context and keep its software fallback on systems without render grants.
pref("gfx.egl.prefer-gles.enabled", true);
// When WebRender cannot use GLES 3 shaders, its GL compositor can still
// present rasterized tiles through a probed GLES 2 display.
pref("gfx.webrender.software.opengl", true);

// No external CDMs or binary codec downloads for this target.
pref("media.eme.enabled", false);
pref("media.gmp-provider.enabled", false);
pref("media.gmp-gmpopenh264.enabled", false);
pref("media.gmp-manager.updateEnabled", false);
