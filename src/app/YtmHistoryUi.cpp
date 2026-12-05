// Ayarlar › Bağlantılar › YouTube Music: the listening history (app/YtmHistory). The switch, the account (or the sign-in:
// the Google window, and a session pasted from a browser for when Google refuses that window) and what Google does not
// promise.
#include "app/AppContext.h"
#include "app/LoginWindow.h"
#include "app/SettingsWidgets.h"
#include "app/YtmHistory.h"
#include "core/I18n.h"
#include "core/Settings.h"
#include "core/Utf.h"
#include "ui/TextBox.h"
#include "ui/Window.h"

#include <filesystem>
#include <string>

namespace st::app {

using ui::Button;
using ui::ButtonKind;

namespace {

void connectWith(std::string cookies) {
    auto* h = ctx().ytmHistory;
    if (!h) return;
    toast(tr(L"YouTube Music oturumu doğrulanıyor…"));
    h->connect(std::move(cookies), [](bool ok, std::wstring nameOrError) {
        if (ok) toast(i18n::format(tr(L"YouTube Music bağlandı: {}"), {nameOrError}));
        else toast(nameOrError, true);
    });
}

#ifndef __APPLE__
// The Google sign-in window: a browser profile of its own, removed again as soon as the window is gone (it holds the
// session unencrypted while open).
void signIn() {
    auto* w = ctx().window;
    if (!ctx().ytmHistory || !w) return;
    YtmHistory::removeLoginDir(0);
    std::error_code ec;
    std::filesystem::create_directories(YtmHistory::loginDir(), ec);
#ifdef _WIN32
    void* const parent = w->hwnd();
#else
    void* const parent = w->gtkWindow();
#endif
    LoginWindow::open(parent, YtmHistory::loginDir().wstring(), YtmHistory::loginSpec(), [](std::string cookies) {
        YtmHistory::removeLoginDir();
        if (cookies.empty()) return toast(tr(L"Google girişi tamamlanmadı."));
        connectWith(std::move(cookies));
    });
}
#endif

} // namespace

void buildYtmHistoryRows(ui::Column* c, const std::function<void()>&) {
    auto* h = ctx().ytmHistory;
    if (!h) return;
    settingsSubheading(c, L"YouTube Music");   // brand name: the same in every language
    settingsToggle(c, tr(L"YouTube Music geçmişine ekle"),
                   tr(L"Gerçekten dinlediğin şarkılar (30 saniyeden uzun bir şarkının yarısı ya da en fazla 4 dakikası) "
                      L"Google hesabının YouTube Music geçmişine eklenir. Yerel dosyalar, radyo, podcast'ler ve gizli "
                      L"oturum gönderilmez."),
                   Settings::get().ytmHistoryEnabled, [](bool v) {
                       Settings::get().ytmHistoryEnabled = v;
                       if (auto* h2 = ctx().ytmHistory) {
                           h2->enabled = v;
                           if (v && !h2->connected()) toast(tr(L"Göndermek için Google hesabınla giriş yap."));
                       }
                   });

    if (h->connected()) {
        std::wstring who = toWide(h->accountName());
        if (!h->accountHandle().empty()) who += L" (" + toWide(h->accountHandle()) + L")";
        std::wstring desc;
        if (h->needsSignIn()) {
            desc = i18n::format(tr(L"Google, {} hesabının oturumunu artık kabul etmiyor. Yeniden giriş yapana kadar "
                                   L"dinlediklerin gönderilmez."),
                                {who});
        } else {
            desc = i18n::format(tr(L"{} olarak bağlısın."), {who});
            // A Google account with several channels: the plays go to the one the sign-in chose (#3).
            desc += std::wstring(L" ") +
                    tr(L"Dinlediklerin bu kanalın geçmişine eklenir (Google hesabında birden çok kanal varsa, "
                       L"girişte seçilen kanalın).");
            if (h->sentThisRun() > 0)
                desc += L" " + i18n::format(tr(L"Bu oturumda {} şarkı geçmişe eklendi."), {std::to_wstring(h->sentThisRun())});
        }
        auto* row = c->add<SettingRow>(h->needsSignIn() ? tr(L"Oturum sona erdi") : std::wstring(L"YouTube Music"), desc);
        auto* out = row->control<Button>(150.f, ButtonKind::Secondary, tr(L"Bağlantıyı kes"), "logout");
        out->onClick = [] {
            if (auto* h2 = ctx().ytmHistory) h2->disconnect();
            toast(tr(L"YouTube Music bağlantısı kesildi"));
        };
    }

    if (!h->connected() || h->needsSignIn()) {
#ifndef __APPLE__
        auto* inRow = c->add<SettingRow>(
            tr(L"Google ile giriş yap"),
            tr(L"Ayrı bir pencerede Google hesabınla giriş yaparsın. Şifren değil, yalnızca oturum bu bilgisayarda "
               L"şifrelenmiş olarak saklanır."));
        auto* in = inRow->control<Button>(130.f, ButtonKind::Primary, tr(L"Giriş yap"), "user");
        in->onClick = [] { signIn(); };
#endif
        auto* pasteRow = c->add<SettingRow>(
            tr(L"Ya da oturumu tarayıcıdan yapıştır"),
            tr(L"Google bu pencerede girişe izin vermezse: tarayıcında music.youtube.com'a giriş yap, geliştirici "
               L"araçlarını aç (F12), Ağ sekmesinde music.youtube.com'a giden bir isteği seç ve istek başlıklarındaki "
               L"\"cookie\" değerini kopyalayıp buraya yapıştır."));
        auto* box = pasteRow->control<ui::TextBox>(320.f, ui::TextBox::Look::Field, tr(L"Cookie başlığı"));
        box->setMasked(true);   // a session: dots on screen, nothing copied back out
        auto* vRow = c->add<SettingRow>(tr(L"Oturumu doğrula"),
                                        tr(L"Oturum YouTube Music'e sorularak doğrulanır, sonra bu bilgisayarda şifrelenmiş "
                                           L"olarak saklanır."));
        auto* verify = vRow->control<Button>(120.f, ButtonKind::Primary, tr(L"Doğrula"), "check");
        auto submit = [box] {
            std::string text = toUtf8(box->text());
            box->setText(L"");
            if (text.empty()) return toast(tr(L"Önce Cookie başlığını yapıştır."), true);
            connectWith(std::move(text));
        };
        verify->onClick = submit;
        box->onSubmit = [submit](const std::wstring&) { submit(); };
    }

    // Maksimum (youtube/PremiumSession): the same session signs the playback requests; said next to the sign-in.
    c->add<SettingRow>(tr(L"Maksimum ses kalitesi"),
                       tr(L"Ses kalitesi Maksimum iken ShadeTube, çaldığı her şarkının oynatma isteğini (YouTube Music'in "
                          L"player isteği) bu Google oturumuyla gönderir: YouTube Premium'un 256 kbps sesi yalnızca böyle "
                          L"gelir. Yüksek ve Veri tasarrufu oturumsuz kalır."));

    c->add<SettingRow>(tr(L"Sınırlar"),
                       tr(L"Google, Recap'e neyin sayıldığını açıklamıyor: şarkılar geçmişinde görünür, ama Recap'te "
                          L"(özellikle dinleme süresinde) nasıl sayılacakları garanti değil. Resmî olmayan bir arayüz "
                          L"kullanıldığı için Google tarafındaki bir değişiklik bunu ShadeTube güncellenene kadar bozabilir."));
}

} // namespace st::app
