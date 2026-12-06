import 'dart:async';
import 'dart:convert';
import 'dart:io';
import 'dart:typed_data';

import 'package:flutter/services.dart';

/// Talking to the panel directly, on its own network or on the household's.
///
/// THIS IS THE NEAR PATH ONLY. The panel refuses every request that does not
/// come from its own network, so this class has no notion of an outside
/// address and cannot acquire one by accident. Reaching the panel remotely is
/// a different route entirely - the relay, in panel_mqtt.dart - which both
/// ends dial out to. PanelController decides which one is in use, and always
/// prefers this one.
///
/// WHY dart:io AND NOT package:http
/// One fewer dependency for a thesis someone has to be able to explain, and
/// [HttpClient] is the thing `package:http` wraps on Android anyway.
///
/// WHY THE TIMEOUTS ARE SHORT
/// The panel answers in about 30 ms on a quiet network. A request that has not
/// come back in three seconds is not slow, it is a panel that is off or a phone
/// on the wrong Wi-Fi — and in both cases the app should say so rather than
/// spin. The exception is a settings write, which the panel deliberately holds
/// while its network task comes round to perform it.
class PanelApi {
  PanelApi(this.host,
      {this.key = '',
      this.user = '',
      this.pass = '',
      this.readTimeout = _read});

  /// Where the panel is.
  final String host;

  /// The panel's `api.key`. Sent on every request.
  final String key;

  /// An administrator's @username and password, after Admin Login. Sent on
  /// every request as two more headers, and empty for everyone else. The panel
  /// decides from them, request by request, whether a change is allowed.
  final String user;
  final String pass;

  final Duration readTimeout;

  static const _read = Duration(seconds: 3);

  /// Used while looking for the panel. Short, so that trying several addresses
  /// feels instant rather than like a hang.
  static const probeTimeout = Duration(milliseconds: 1200);

  /// Must be LONGER than the panel's own API_WAIT_MS, which is 8 s.
  ///
  /// The panel holds a settings write while its network task comes round, and
  /// answers 202 if that takes too long. If the app gave up first it would
  /// report a timeout for a write the panel was about to make — the exact
  /// failure the 202 exists to prevent.
  static const _write = Duration(seconds: 12);

  HttpClient _client(Duration timeout) => HttpClient()
    ..connectionTimeout = timeout
    ..idleTimeout = const Duration(seconds: 5);

  Map<String, String> get _headers => {
        if (key.isNotEmpty) 'X-LifeSense-Key': key,
        if (user.isNotEmpty) 'X-LifeSense-User': user,
        if (pass.isNotEmpty) 'X-LifeSense-Pass': pass,
      };

  Future<Map<String, dynamic>> _get(String path) async {
    final c = _client(readTimeout);
    try {
      final req =
          await c.getUrl(Uri.parse('http://$host$path')).timeout(readTimeout);
      _headers.forEach(req.headers.set);
      final res = await req.close().timeout(readTimeout);
      final body = await res.transform(utf8.decoder).join().timeout(readTimeout);
      if (res.statusCode == 401) {
        throw PanelAuthException(fromPanel: PanelAuthException.isPanelRefusal(body));
      }
      if (res.statusCode != 200) {
        // The panel's own words when it gave any - "only an administrator can
        // do that" is more use on a screen than a status code.
        String? why;
        try {
          why = (jsonDecode(body) as Map<String, dynamic>)['error'] as String?;
        } on Object {
          why = null;
        }
        throw PanelException(why ?? 'the panel answered ${res.statusCode}');
      }
      return jsonDecode(body) as Map<String, dynamic>;
    } finally {
      c.close(force: true);
    }
  }

  Future<Map<String, dynamic>> _post(String path, Object body) async {
    final c = _client(_write);
    try {
      final req =
          await c.postUrl(Uri.parse('http://$host$path')).timeout(_write);
      req.headers.contentType = ContentType.json;
      _headers.forEach(req.headers.set);

      // SET Content-Length, WHICH MEANS SENDING THE BODY AS BYTES.
      //
      // This is not a style choice. Without an explicit contentLength, Dart
      // sends the request with Transfer-Encoding: chunked - and the ESP32's
      // WebServer cannot read a chunked body at all. It sizes the read from
      // Content-Length, finds none, reads nothing, and hands the handler an
      // empty string, which comes back as "body is not JSON".
      //
      // Every POST in the app failed this way: the settings, both toggles, the
      // volume, renaming a module, forgetting one. It looked like six broken
      // controls and was one missing header. Confirmed on the panel by hand:
      // the identical request with Content-Length returns 200 and with
      // Transfer-Encoding: chunked returns 400.
      final payload = utf8.encode(jsonEncode(body));
      req.contentLength = payload.length;
      req.add(payload);
      final res = await req.close().timeout(_write);
      final text = await res.transform(utf8.decoder).join().timeout(_write);
      final decoded = jsonDecode(text) as Map<String, dynamic>;
      if (res.statusCode == 401) throw const PanelAuthException();
      // 202 means the panel accepted the change but had not performed it yet -
      // its network task was busy, which it is for a few seconds after a
      // restart. Not a failure, and reporting it as one would show an error for
      // a setting that then changed. The caller re-reads either way.
      if (res.statusCode == 202) return decoded;
      if (res.statusCode != 200) {
        // The panel explains itself in the body — "no such setting, or value
        // rejected" — and that sentence is far more use to the person than the
        // status code, so it is what gets shown.
        throw PanelException(decoded['error']?.toString() ??
            'the panel answered ${res.statusCode}');
      }
      return decoded;
    } finally {
      c.close(force: true);
    }
  }

  Future<Map<String, dynamic>> status() => _get('/api/status');

  Future<Map<String, dynamic>> config() => _get('/api/config');

  /// The component register: every part, its verdict and what it last
  /// said. A separate request from the status because it is a kilobyte
  /// that changes when a sensor fails, not three times a minute.
  Future<Map<String, dynamic>> health() => _get('/api/health');


  /// Change one setting. [path] is `section.key`, exactly as `config.json`
  /// nests it and exactly as the Telegram menu names it.
  ///
  /// The value goes as text on purpose: the panel stores it as whatever type
  /// that setting already has, which is what stops a ten-digit chat id being
  /// truncated into a 32-bit integer. Sending a typed JSON number here would
  /// take that decision away from the one place that gets it right.
  ///
  /// Returns the panel's reply. `queued: true` means it was accepted but not
  /// performed yet, so the caller should pause before re-reading.
  Future<Map<String, dynamic>> setConfig(String path, String value) =>
      _post('/api/config', {'path': path, 'value': value});

  /// Acknowledge the live alert. Idempotent: acknowledging nothing is fine.
  Future<Map<String, dynamic>> ack() => _post('/api/ack', const {});

  /// Which days the card has a file for, and how big each one is.
  Future<Map<String, dynamic>> logDates() => _get('/api/log/dates');

  /// One window of the day's rows. [from] is a byte offset, which is what the
  /// previous page's `next` returns - skipping by row number would mean the
  /// panel reading every row it skipped.
  Future<Map<String, dynamic>> logPage(String date, int from, int limit) =>
      _get('/api/log?date=$date&from=$from&limit=$limit');

  /// The address a BROWSER opens to download the whole day as a file.
  ///
  /// The key goes in the URL because a browser will not send a custom header,
  /// and a browser is the point: it saves the file into the phone's Downloads
  /// folder, where the household can actually attach it to an email or copy it
  /// to a laptop. The panel refuses this address from outside the house exactly
  /// as it refuses every other one.
  Uri rawLogUrl(String date) => Uri.parse(
      'http://$host/api/log/raw?date=$date${key.isEmpty ? '' : '&key=$key'}');

  /// The whole day, byte for byte as the card holds it.
  ///
  /// Fetched whole rather than rebuilt from the rows the screen already has:
  /// the rows lose their line endings on the way through JSON, and the point
  /// of a download is a file identical to the one on the card. The panel
  /// sends the length first (streamFile sets Content-Length), so [onProgress]
  /// can report a true percentage rather than a spinner.
  Future<Uint8List> rawLog(String date,
      {void Function(int got, int total)? onProgress}) async {
    final c = _client(_write);
    try {
      final req = await c.getUrl(rawLogUrl(date)).timeout(_write);
      _headers.forEach(req.headers.set);
      final res = await req.close().timeout(_write);
      if (res.statusCode == 401) throw const PanelAuthException();
      if (res.statusCode != 200) {
        throw PanelException('the panel answered ${res.statusCode}');
      }
      final total = res.contentLength; // -1 if the panel did not say
      final out = BytesBuilder(copy: false);
      await for (final part in res.timeout(_write)) {
        out.add(part);
        onProgress?.call(out.length, total);
      }
      return out.takeBytes();
    } finally {
      c.close(force: true);
    }
  }

  // ---- administrators ---------------------------------------------------------

  /// Check an administrator's @username and password. Returns the role the
  /// panel answers with, "admin" or "owner"; a wrong pair throws a
  /// [PanelException] saying so (403, never 401 - see apiHandleAdminLogin).
  Future<String> adminLogin(String user, String pass) async {
    final r = await _post('/api/admin/login', {'user': user, 'pass': pass});
    return (r['role'] as String?) ?? 'admin';
  }

  /// The administrators, owner first. Administrators only.
  Future<List<String>> adminList() async {
    final r = await _get('/api/admin/list');
    return ((r['admins'] as List?) ?? const []).map((e) => '$e').toList();
  }

  /// Appoint an administrator, or give an existing one a new password.
  Future<Map<String, dynamic>> adminAdd(String user, String pass) =>
      _post('/api/admin/add', {'user': user, 'pass': pass});

  /// Remove an administrator. The owner only.
  Future<Map<String, dynamic>> adminRemove(String user) =>
      _post('/api/admin/remove', {'user': user});

  /// Rename one remote module.
  Future<Map<String, dynamic>> renameNode(int id, String name) =>
      _post('/api/node', {'id': id, 'name': name});

  /// Forget one remote module. It reappears if it is still powered on -
  /// the mesh has no way to refuse a unit, and the screen says so.
  Future<Map<String, dynamic>> forgetNode(int id) =>
      _post('/api/node', {'id': id, 'action': 'forget'});

  /// The anomaly model's two buttons: `retrain` (re-fit from the panel's
  /// memory now) or `reset` (back to the written routine and the PC model).
  /// Accepted at once and done on the panel's next pass.
  Future<Map<String, dynamic>> modelAction(String action) =>
      _post('/api/model', {'action': action});

}

class PanelException implements Exception {
  const PanelException(this.message);
  final String message;
  @override
  String toString() => message;
}

/// The panel is there and will not answer without the right password.
/// Separate from [PanelException] because it is the one failure the household
/// can fix, and the app should ask rather than complain.
class PanelAuthException extends PanelException {
  const PanelAuthException({this.fromPanel = true})
      : super('the panel needs its password');

  /// Whether the refusal came from a LifeSense panel at all.
  ///
  /// A 401 ON ITS OWN PROVES NOTHING, and it cost a household its connection
  /// (28 Sept). Routers, modems and IP cameras answer 401 to any path they
  /// guard, so the search took one of them for the panel at home, saved its
  /// address, and asked for a password that could never open it. The panel's
  /// own refusal is a JSON body with `"ok": false` and an `error` naming the
  /// password - nothing else on a home network answers that way.
  final bool fromPanel;

  static bool isPanelRefusal(String body) {
    try {
      final j = jsonDecode(body);
      return j is Map<String, dynamic> &&
          j['ok'] == false &&
          (j['error']?.toString().contains('password') ?? false);
    } on Object {
      return false;
    }
  }
}

/// Finding the panel without anybody typing an address.
///
/// ONE RULE: SAME NETWORK, DIRECT. The phone and the panel are on the same
/// Wi-Fi - the household router, or the phone hotspot the panel was given - or
/// the app goes remote. Nothing else is looked for.
///
/// The panel's own Wi-Fi (`LifeSense-Panel`, 192.168.4.1) used to be tried
/// first, and it was the source of the "it says connected but the app cannot
/// find it" confusion: that network has no internet, so Android quietly sends
/// the app's traffic over mobile data instead, where 192.168.4.1 does not
/// exist. Fixing that means asking every household to switch mobile data off,
/// so the app no longer relies on it at all.
///
/// THE FAST PATH is the address the panel was last found at, when the phone
/// is on that same network - one request, milliseconds. THE FALLBACK IS A SCAN
/// of the /24 the phone is on: all 254 addresses at once, a second or two.
/// That is also what finds the panel again after the router gives it a new
/// address.
///
/// WHY IT VERIFIES RATHER THAN TRUSTING PORT 80
/// A router's own admin page, a printer and a smart TV all answer on port 80.
/// Only something returning a JSON document with `proto` and `person_state` in
/// it is a panel — or something answering 401, because nothing else on a home
/// network refuses this particular path.
class PanelFinder {
  /// The panel's address, or null if it could not be found.
  ///
  /// [onNote] reports progress in words the household can read, because a
  /// second of silence with no explanation reads as a broken app.
  static Future<String?> find(
      {String? remembered, void Function(String note)? onNote}) async {
    onNote?.call('Looking for the panel…');
    final net = await subnet();
    if (net == null) {
      onNote?.call('This phone is not on Wi-Fi.');
      return null; // not on Wi-Fi: remote is the only way
    }

    // Where it was last time, if that is this network.
    if (remembered != null &&
        remembered.startsWith(net) &&
        await isPanel(remembered)) {
      return remembered;
    }

    onNote?.call('Searching this Wi-Fi (${net}x)…');
    final found = await scan(net);
    return found.isEmpty ? null : found.first;
  }

  /// The /24 the phone is sitting on, e.g. `192.168.100.`, or null when the
  /// phone is not on Wi-Fi at all.
  static Future<String?> subnet() async {
    final ip = await wifiAddress();
    return ip?.substring(0, ip.lastIndexOf('.') + 1);
  }

  static const _net = MethodChannel('lifesense/net');

  /// This phone's address on Wi-Fi, e.g. `192.168.100.57`, or null.
  ///
  /// ANDROID IS ASKED FIRST, and it is the answer that counts: it knows which
  /// network is the Wi-Fi (MainActivity.kt). This used to take the first
  /// private address in Dart's interface list - and Android keeps a
  /// mobile-network address for VoLTE calls even with mobile data off, often
  /// in 10.x, which is a private range too. So the app could search the
  /// carrier's network instead of the house's, find nothing, and open the
  /// relay while standing beside the panel. That was the "connecting through
  /// the relay" on opening, at home, on 25 September.
  static Future<String?> wifiAddress() async {
    try {
      final ip = await _net.invokeMethod<String>('wifiAddress');
      if (ip != null && ip.isNotEmpty) return ip;
    } on Object {
      // Not Android, or an older build of this app: fall through.
    }
    return _fromInterfaces();
  }

  /// The fallback, needed when this phone IS the hotspot: Android does not
  /// count the phone's own hotspot as a Wi-Fi network it has joined. Mobile
  /// interfaces are skipped by name, and Wi-Fi and hotspot ones preferred.
  static Future<String?> _fromInterfaces() async {
    try {
      final ifaces = await NetworkInterface.list(
        type: InternetAddressType.IPv4,
        includeLoopback: false,
        includeLinkLocal: false,
      );
      final mobile = RegExp(r'^(rmnet|ccmni|pdp|ppp|tun|clat|v4-|dummy|ims)');
      final wifi = RegExp(r'^(wlan|swlan|ap|softap|wigig|eth)');
      String? other;
      for (final i in ifaces) {
        if (mobile.hasMatch(i.name)) continue;
        for (final a in i.addresses) {
          final ip = a.address;
          final private = ip.startsWith('192.168.') ||
              ip.startsWith('10.') ||
              RegExp(r'^172\.(1[6-9]|2\d|3[01])\.').hasMatch(ip);
          if (!private) continue;
          if (wifi.hasMatch(i.name)) return ip;
          other ??= ip;
        }
      }
      return other;
    } on Object {
      // Listing interfaces can throw with Wi-Fi off. Not being able to look is
      // the same answer as looking and finding nothing.
      return null;
    }
  }

  /// Every address on [net] that answers as a panel.
  static Future<List<String>> scan(String net) async {
    final found = <String>[];

    // All 254 at once; an address with nothing on it costs only its timeout.
    // 1.5 s, raised from 0.4: with 254 knocks going out together the phone
    // has 254 addresses to look up on the Wi-Fi first, and the ESP32's radio
    // naps between beacons - 0.4 s could expire before the panel was even
    // asked. This search used to hide behind the panel's own Wi-Fi and was
    // rarely the path that found it; now it is the only one.
    await Future.wait(List.generate(254, (i) async {
      final ip = '$net${i + 1}';
      try {
        final s = await Socket.connect(ip, 80,
            timeout: const Duration(milliseconds: 1500));
        s.destroy();
        if (await isPanel(ip)) found.add(ip);
      } on Object {
        // Nothing listening. By far the common case.
      }
    }));

    found.sort();
    return found;
  }

  /// Does this address answer as a panel? A 401 counts only if it is the
  /// PANEL's refusal (see [PanelAuthException.fromPanel]): then it is plainly
  /// there and just wants its password, which the app asks for next.
  static Future<bool> isPanel(String host) async {
    try {
      final body =
          await PanelApi(host, readTimeout: PanelApi.probeTimeout).status();
      return body.containsKey('proto') && body.containsKey('person_state');
    } on PanelAuthException catch (e) {
      return e.fromPanel;
    } on Object {
      return false;
    }
  }
}
