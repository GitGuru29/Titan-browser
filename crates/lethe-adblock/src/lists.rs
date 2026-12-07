//! Curated default ad, tracker, and search-redirector filter rules.

/// Built-in rules using AdBlock Plus / hosts syntax so they pass through the
/// exact same parser and exception logic as user-supplied lists.
pub const DEFAULT_RULES: &str = r#"
! Major ad networks & tracking beacons
||doubleclick.net^
||adservice.google.com^
||googlesyndication.com^
||googleadservices.com^
||pagead2.googlesyndication.com^
||amazon-adsystem.com^
||adsystem.com^
||taboola.com^
||outbrain.com^
||criteo.com^
||criteo.net^
||pubmatic.com^
||rubiconproject.com^
||openx.net^
||adnxs.com^
||appnexus.com^
||adsrvr.org^
||advertising.com^
||media.net^
||scorecardresearch.com^
||quantserve.com^
||moatads.com^
||adsymptotic.com^
||revcontent.com^
||mgid.com^
||zemanta.com^
||sharethrough.com^
||triplelift.com^
||indexexchange.com^
||casalemedia.com^
||bidswitch.net^
||smartadserver.com^
||adform.net^
||yieldmo.com^
||sovrn.com^
||33across.com^
||undertone.com^
||teads.tv^
||spotxchange.com^
||chartbeat.com^
||hotjar.com^
||segment.io^
||mixpanel.com^
||amplitude.com^
||branch.io^
||adjust.com^
||appsflyer.com^
||kochava.com^
||singular.net^
||omtrdc.net^
||demdex.net^
||bluekai.com^
||krxd.net^
||rlcdn.com^
||exelator.com^
||eyeota.net^
||lotame.com^
||liveramp.com^
||crwdcntrl.net^
||narrative.io^
||clickserve.dartsearch.net^
||an.yandex.ru^
||mc.yandex.ru^
||ads.yahoo.com^
||analytics.twitter.com^
||ads-twitter.com^
||pixel.facebook.com^
||connect.facebook.net^
||bat.bing.com^

! Search engine sponsored-ad click redirectors & ad paths
||duckduckgo.com/y.js^
||links.duckduckgo.com/y.js^
||google.com/aclk^
||www.google.com/aclk^
||bing.com/aclick^
||www.bing.com/aclick^
||r.search.yahoo.com/_ylt=
||search.yahoo.com/click^
"#;
