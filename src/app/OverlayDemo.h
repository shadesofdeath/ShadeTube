#pragma once
// Dev: SHADETUBE_OVERLAY_DEMO drives the overlay family (menus, submenus, dialogs, toasts, the command palette) at
// set times after startup, for --screenshot checks of their looks and animations (DEVELOPMENT.md 5.4). Steps are
// `<action>@<ms>[=<arg>]`, separated by ';':
//   menu=x,y      the track menu (the playing song, else a sample one) at window DIPs x,y
//   sleep=x,y     the sleep timer menu
//   addmenu=x,y   the "Çalma listesine ekle" menu of a sample song (filterable)
//   key=<combo>   posts that key to the main window (plain keys: Down, Right, Escape, S...)
//   type=<text>   posts the text as characters (WM_CHAR): typing into the focused field
//   clearqueue    "Sırayı temizle" with its "Geri al" toast
//   hover=x,y     the pointer rests at window DIPs x,y (Window::simulatePointer)
//   dialog        a delete confirmation dialog
//   toast=<text>  a toast ("!" first = an error); toastaction=<text>: one with an action button
//   palette[=q]   the command palette
//   songinfo[=Artist - Title]  the "Şarkı hakkında" dialog (that song, else the playing / a sample one)
//   queuemenu[=x,y] the queue panel picker's menu under the picker (several queues), or at window DIPs x,y;
//                 queuenew / queuemove / queuedelete: its dialogs
//   stationbuilder[=id|first] the radio builder's dialog: a new station, or the saved one to edit
//   stationstart=<id> plays that saved station
//   smartreorder  "Akıllı sırala" (app/SmartReorder) over the queue, else over 24 sample songs (ids overlay-demo-1..24:
//                 their keys / tempos from the sandbox's bpm.json)
//   stats         logs the acrylic captures made so far and the bytes held
//   download      downloads the playing song (Downloads)
//   usematch=<video id>  picks that YouTube video for the playing song as "Yanlış eşleşme?" does (applyMatchPick)
//   spotifyimport=<path>  reads that Spotify data export (zip / folder / json) and shows the import's summary
namespace st::app::overlaydemo {

void schedule();   // App, once the main window exists

} // namespace st::app::overlaydemo
