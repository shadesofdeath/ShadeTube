#pragma once
// The app-wide proxy setting (core/Proxy): kept in settings.json (proxyMode / proxyHost / proxyPort / proxyUser /
// proxyBypassLocal), the password DPAPI-encrypted in proxy.dat in the profile. Its rows (Ayarlar › Bağlantılar ›
// Proxy) are buildProxyRows() (app/SettingsWidgets.h).

namespace st::app::proxysettings {

// Applies the saved setting. Startup, before the app's first request (main.cpp).
void applySaved();

// A toast when the proxy itself fails (unreachable, credentials refused...): at most one every few seconds.
// UI thread, after Dispatcher::init; uninstallNotices() before Dispatcher::shutdown.
void installNotices();
void uninstallNotices();

} // namespace st::app::proxysettings
