// Generated from `coreport_test locale` on Windows (the "dates" lines): LOCALE_SABBREVDAYNAME*, the month form
// GetDateFormatEx puts next to a day ("d MMMM"), LOCALE_SMONTHDAY and LOCALE_SLONGDATE per UI language. Linux only.
constexpr DateData kDateData[] = {
    {"tr",   // 3 Eylül 2026 Perşembe
     {L"Paz", L"Pzt", L"Sal", L"Çar", L"Per", L"Cum", L"Cmt"},
     {L"Ocak", L"Şubat", L"Mart", L"Nisan", L"Mayıs", L"Haziran", L"Temmuz", L"Ağustos", L"Eylül", L"Ekim", L"Kasım", L"Aralık"},
     L"d MMMM", L"d MMMM yyyy dddd"},
    {"en",   // Thursday, September 3, 2026
     {L"Sun", L"Mon", L"Tue", L"Wed", L"Thu", L"Fri", L"Sat"},
     {L"January", L"February", L"March", L"April", L"May", L"June", L"July", L"August", L"September", L"October", L"November", L"December"},
     L"MMMM d", L"dddd, MMMM d, yyyy"},
    {"de",   // Donnerstag, 3. September 2026
     {L"So", L"Mo", L"Di", L"Mi", L"Do", L"Fr", L"Sa"},
     {L"Januar", L"Februar", L"März", L"April", L"Mai", L"Juni", L"Juli", L"August", L"September", L"Oktober", L"November", L"Dezember"},
     L"d. MMMM", L"dddd, d. MMMM yyyy"},
    {"es",   // jueves, 3 de septiembre de 2026
     {L"do.", L"lu.", L"ma.", L"mi.", L"ju.", L"vi.", L"sá."},
     {L"enero", L"febrero", L"marzo", L"abril", L"mayo", L"junio", L"julio", L"agosto", L"septiembre", L"octubre", L"noviembre", L"diciembre"},
     L"d 'de' MMMM", L"dddd, d' de 'MMMM' de 'yyyy"},
    {"fr",   // jeudi 3 septembre 2026
     {L"dim.", L"lun.", L"mar.", L"mer.", L"jeu.", L"ven.", L"sam."},
     {L"janvier", L"février", L"mars", L"avril", L"mai", L"juin", L"juillet", L"août", L"septembre", L"octobre", L"novembre", L"décembre"},
     L"d MMMM", L"dddd d MMMM yyyy"},
    {"pt",   // quinta-feira, 3 de setembro de 2026
     {L"dom", L"seg", L"ter", L"qua", L"qui", L"sex", L"sáb"},
     {L"janeiro", L"fevereiro", L"março", L"abril", L"maio", L"junho", L"julho", L"agosto", L"setembro", L"outubro", L"novembro", L"dezembro"},
     L"d 'de' MMMM", L"dddd, d' de 'MMMM' de 'yyyy"},
    {"ru",   // 3 сентября 2026 г.
     {L"Вс", L"Пн", L"Вт", L"Ср", L"Чт", L"Пт", L"Сб"},
     {L"января", L"февраля", L"марта", L"апреля", L"мая", L"июня", L"июля", L"августа", L"сентября", L"октября", L"ноября", L"декабря"},
     L"d MMMM", L"d MMMM yyyy 'г.'"},
    {"uk",   // 3 вересня 2026 р.
     {L"Нд", L"Пн", L"Вт", L"Ср", L"Чт", L"Пт", L"Сб"},
     {L"січня", L"лютого", L"березня", L"квітня", L"травня", L"червня", L"липня", L"серпня", L"вересня", L"жовтня", L"листопада", L"грудня"},
     L"d MMMM", L"d MMMM yyyy' р.'"},
    {"id",   // Kamis, 03 September 2026
     {L"Min", L"Sen", L"Sel", L"Rab", L"Kam", L"Jum", L"Sab"},
     {L"Januari", L"Februari", L"Maret", L"April", L"Mei", L"Juni", L"Juli", L"Agustus", L"September", L"Oktober", L"November", L"Desember"},
     L"d MMMM", L"dddd, dd MMMM yyyy"},
    {"ja",   // 2026年9月3日
     {L"日", L"月", L"火", L"水", L"木", L"金", L"土"},
     {L"1月", L"2月", L"3月", L"4月", L"5月", L"6月", L"7月", L"8月", L"9月", L"10月", L"11月", L"12月"},
     L"M月d日", L"yyyy'年'M'月'd'日'"},
    {"ko",   // 2026년 9월 3일 목요일
     {L"일", L"월", L"화", L"수", L"목", L"금", L"토"},
     {L"1월", L"2월", L"3월", L"4월", L"5월", L"6월", L"7월", L"8월", L"9월", L"10월", L"11월", L"12월"},
     L"M월 d일", L"yyyy'년' M'월' d'일' dddd"},
    {"zh",   // 2026年9月3日
     {L"周日", L"周一", L"周二", L"周三", L"周四", L"周五", L"周六"},
     {L"一月", L"二月", L"三月", L"四月", L"五月", L"六月", L"七月", L"八月", L"九月", L"十月", L"十一月", L"十二月"},
     L"M月d日", L"yyyy'年'M'月'd'日'"},
};
