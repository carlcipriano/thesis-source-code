import 'dart:async';

import 'package:flutter/foundation.dart';

import 'alarm_watch.dart';
import 'downloads.dart';
import 'model.dart';
import 'panel_api.dart';
import 'panel_mqtt.dart';
import 'panel_store.dart';
import 'relay_config.dart';

/// Who is using this phone, as far as the panel is concerned.
///
/// user  - everybody, until they log in: Home, alerts, read-only Settings,
///         and today's two charts on Data.
/// admin - changes settings, renames and forgets modules, reads and downloads
///         any day, and appoints other administrators.
/// owner - an administrator who can also remove administrators. One person,
///         compiled into the panel's firmware.
enum AdminRole { user, admin, owner }

/// How the app is getting on with the panel right now.
enum Conn {
  /// Still looking for the panel, or has not looked yet.
  searching,

  /// Found it, and it wants its password.
  needsPassword,

  /// The panel is not on this network, and the app is offering to reach it
  /// through the relay instead. Waiting for the household to say yes.
  awayOffer,

  /// Could not find a panel on this network at all.
  notFound,

  /// Talking to it. [PanelController.state] is live.
  live,

  /// It was answering and has stopped. The last readings are still on screen,
  /// with their age, because a five-second gap is not worth blanking a display
  /// over and a five-minute one needs saying out loud.
  lost,
}

/// Holds the live panel state and keeps it current.
///
/// ONE RULE FOR THE HOUSEHOLD: on the same Wi-Fi as the panel - the house's
/// router, or the phone hotspot the panel uses - the app connects directly. On
/// any other network, or on mobile data, it connects remotely. Open the app,
/// type the password once; there is no address to find out or type, and the
/// panel's own Wi-Fi is never needed (see [PanelFinder] for why it was
/// dropped).
///
/// WHY POLLING AND NOT A PUSH
/// The panel is an ESP32 with one job. Holding a socket open per phone would
/// cost memory it has not got, and would have to be serviced by the task that
/// also answers the mesh. A GET every three seconds costs it about 30 ms of one
/// low-priority task, and it fails in a way that is trivial to recover from:
/// the next one just works. Every phone is served the same once-a-second
/// snapshot, which is why a fifth phone costs almost nothing.
///
/// TWO ROUTES, AND DIRECT IS ALWAYS TRIED FIRST
///
/// The panel refuses any HTTP request that did not come from its own network,
/// so the direct path genuinely cannot be reached from outside the house. What
/// reaches it from away is the relay: the panel publishes its status to a
/// broker on the internet every thirty seconds and the phone subscribes. Both
/// ends dial OUT, which is the whole reason it works at all - neither a school
/// Wi-Fi nor a phone hotspot will accept an inbound connection.
///
/// The relay is strictly the fallback. It is opened only after the direct path
/// has failed, and while it is open the app quietly re-tries the direct path
/// every twenty seconds so that walking back into the house puts the app back
/// on the fast, private route without anybody touching anything.
///
/// WHAT THE RELAY DOES NOT CHANGE. Alerts still go out by Telegram, and by SMS
/// when the internet is down, from the panel itself - with this app installed
/// or not. The app is a way of looking, never the way of being told. That is
/// why a broker outage is an inconvenience here and not a safety failure.
///
/// WHY THE OLD READINGS STAY ON SCREEN WHEN IT STOPS ANSWERING
/// A phone that walks out of range for two seconds should not wipe the screen
/// and alarm the household. What it must never do is show a stale reading as
/// though it were current, so [Conn.lost] keeps the numbers and puts the age of
/// them in front of the person.
class PanelController extends ChangeNotifier {
  PanelController();

  static const _period = Duration(seconds: 3);

  /// How long the panel may be silent before the app stops calling itself live.
  /// Three missed polls: long enough to ride out a phone changing access point,
  /// short enough that nobody is misled for long.
  static const _graceMs = 10000;

  /// The same idea for the relay, scaled to the relay's own rhythm.
  ///
  /// The panel publishes every thirty seconds, so ten would declare it lost
  /// between two perfectly normal heartbeats. Ninety is three missed ones -
  /// the same judgement as the direct path, measured against a clock that ticks
  /// ten times more slowly.
  static const _relayGraceMs = 90000;

  /// How often, while on the relay, to see whether the panel is within reach
  /// again.
  ///
  /// Normally a single request to the address the panel was last found at;
  /// a scan only on a Wi-Fi not yet looked on. See [_findHome].
  static const _homeCheckMs = 20000;

  PanelSettings _settings = const PanelSettings();
  PanelSettings get settings => _settings;

  Conn _conn = Conn.searching;
  Conn get conn => _conn;

  PanelState? _state;

  /// What the screens render. Null until the first successful fetch.
  PanelState? get state => _state;

  /// The panel's parameter file, as fetched. Null until the settings screen has
  /// asked for it.
  Map<String, dynamic>? _config;
  Map<String, dynamic>? get config => _config;

  DateTime? _lastSuccess;
  String? _lastError;
  String? get lastError => _lastError;

  /// What the app is doing, in words, while it looks.
  String _note = '';
  String get note => _note;

  Timer? _timer;

  // ---- the away route -------------------------------------------------------

  /// Open only while the phone cannot reach the panel directly. Null is the
  /// normal, healthy state and is what every other method tests against to
  /// decide which route it is on.
  PanelMqtt? _relay;

  /// The last status the relay delivered, and when it arrived here.
  ///
  /// KEPT AS THE RAW DOCUMENT rather than only as a parsed [PanelState],
  /// because the parsed one has to be rebuilt every few seconds so the age on
  /// the home screen ticks upwards. A status that arrived twenty seconds ago
  /// has to READ as twenty seconds old, not stay frozen at the half second it
  /// was when the panel published it.
  Map<String, dynamic>? _relayBody;
  DateTime? _relayAt;

  /// When the direct path was last tried while on the relay.
  DateTime? _lastHomeCheck;

  /// True while the app is reaching the panel through the relay rather than
  /// directly. The screens use it to say so, and to word what is slower.
  bool get remote => _relay != null;

  /// How long since the panel last answered. Null before the first answer.
  Duration? get sinceLastReading =>
      _lastSuccess == null ? null : DateTime.now().difference(_lastSuccess!);

  /// The direct path, using the same password logic as the relay.
  ///
  /// WHY IT IS [_relayKey] AND NOT `_settings.key`. A phone that has only ever
  /// used the relay has no stored password - it was never near the panel to be
  /// asked for one. When it finally IS near, the direct path would send no key
  /// at all, the panel would refuse it, and the app would land on a password
  /// prompt for a household that has never been given a password to type. So
  /// both routes fall back to the shipped default, which is what the panel is
  /// still set to. A household that changed `api.key` gets a 401 and is asked
  /// properly, which is the correct outcome rather than a workaround.
  PanelApi? get _api => _settings.configured
      ? PanelApi(_settings.host!,
          key: _relayKey,
          user: _settings.adminUser,
          pass: _settings.adminPass)
      : null;

  /// The password used to authorise a command sent through the relay.
  ///
  /// The panel's own `api.key`, which is also what the direct path sends in a
  /// header. A phone that has been near the panel has the household's real one
  /// stored; a phone that never has - the case this whole relay exists for -
  /// falls back to the shipped default, which is what the panel is still set
  /// to. If a household changes `api.key` and does not tell the app, remote
  /// commands come back refused, and the panel's own word for it is what the
  /// screen shows.
  String get _relayKey =>
      _settings.key.isEmpty ? RelayConfig.defaultPanelKey : _settings.key;

  /// Everything the first launch does, and everything a later launch does too.
  ///
  /// A remembered panel is tried straight away. If it does not answer - a
  /// different Wi-Fi, a panel that was restarted onto another network - the app
  /// looks again by itself rather than showing an error and waiting to be told.
  Future<void> start() async {
    _settings = await PanelStore.load();
    _ensureAlarmWatch(); // not awaited: it must not hold up finding the panel

    // The remembered address is worth one quick try ONLY on its own network.
    // Tried from anywhere else, it fails, and failing first would take the app
    // remote before it had even looked on the Wi-Fi it is actually on.
    final net = await PanelFinder.subnet();
    if (_settings.configured &&
        net != null &&
        (_settings.host?.startsWith(net) ?? false)) {
      _set(Conn.searching);
      await refresh();
      if (_conn == Conn.live || _conn == Conn.needsPassword) {
        _restartTimer();
        return;
      }
      // The remembered address has gone quiet. Look for it properly.
    }
    await search();
  }

  /// Look for the panel and remember where it was found.
  Future<void> search() async {
    _note = '';
    _set(Conn.searching);

    final host = await PanelFinder.find(remembered: _settings.host, onNote: (n) {
      _note = n;
      notifyListeners();
    });

    if (host == null) {
      _note = '';
      // NOT AN ERROR ANY MORE. The panel not being on this network is the
      // ordinary condition for a phone that is out of the house, so the app
      // offers the other route instead of declaring failure.
      await _offerAway();
      return;
    }

    _settings = _settings.copyWith(host: host);
    await PanelStore.save(_settings);
    _note = '';
    await _dropRelay(); // direct wins whenever it is available
    await refresh();
    _restartTimer();
  }

  /// The panel is out of reach. Offer the relay, or open it if this phone has
  /// already agreed to what that means.
  Future<void> _offerAway() async {
    if (!RelayConfig.enabled) {
      _set(Conn.notFound);
      return;
    }
    if (!_settings.awayAccepted) {
      // Stop polling while the question is on screen. Without this the timer
      // keeps failing against a panel that is not there and keeps re-asking a
      // question that is already being asked.
      _timer?.cancel();
      _timer = null;
      _set(Conn.awayOffer);
      return;
    }
    await connectAway();
  }

  /// Accept the away notice, and connect. Called by the button on that notice.
  Future<void> acceptAway() async {
    _settings = _settings.copyWith(awayAccepted: true);
    await PanelStore.save(_settings);
    await connectAway();
  }

  /// Say no to the relay. Nothing is remembered, so it will be offered again
  /// the next time the panel cannot be reached - declining is for now, not
  /// forever.
  void declineAway() {
    _timer?.cancel();
    _timer = null;
    _set(Conn.notFound);
  }

  /// Open the relay and wait for the panel's retained status.
  ///
  /// WHY THERE IS A WAIT AT ALL. The panel publishes its status retained, so
  /// the broker hands over the last one the instant this subscribes - usually
  /// within a second. Waiting for it rather than returning immediately means
  /// the household sees readings appear, instead of a connected app with an
  /// empty screen for a moment, which reads as a failure.
  Future<void> connectAway() async {
    _note = 'Connecting through the relay…';
    _set(Conn.searching);

    final relay = PanelMqtt(
      host: RelayConfig.host,
      port: RelayConfig.port,
      username: RelayConfig.username,
      password: RelayConfig.password,
      baseTopic: RelayConfig.baseTopic,
      panelKey: _relayKey,
    )
      ..onStatus = _onRelayStatus
      ..adminUser = _settings.adminUser
      ..adminPass = _settings.adminPass;

    final problem = await relay.connect();
    if (problem != null) {
      _note = '';
      _lastError = problem;
      _set(_state == null ? Conn.notFound : Conn.lost);
      return;
    }

    _relay = relay;
    _note = 'Waiting for the panel…';
    notifyListeners();

    // Up to eight seconds. The retained message is normally immediate; this
    // covers a panel that has never published, where the broker has nothing
    // to hand over and the app must wait for a real heartbeat.
    for (var i = 0; i < 16 && _relayBody == null; i++) {
      await Future<void>.delayed(const Duration(milliseconds: 500));
    }
    _note = '';

    if (_relayBody == null) {
      // Connected to the broker, but the panel has never said anything. That
      // is a different failure from "no internet" and is worth distinguishing,
      // because the fix is at the panel rather than on the phone.
      _lastError = 'The relay is reachable, but the panel has not reported to '
          'it. Check the panel is powered on and has internet.';
      _set(_state == null ? Conn.notFound : Conn.lost);
    } else {
      _set(Conn.live);
    }
    _restartTimer();
  }

  /// Close the relay. Called whenever the direct path becomes available, and
  /// when the panel is forgotten.
  Future<void> _dropRelay() async {
    final r = _relay;
    if (r == null) return;
    _relay = null;
    _relayBody = null;
    _relayAt = null;
    await r.disconnect();
  }

  /// A status arrived over the relay. Called from [PanelMqtt] on every one.
  void _onRelayStatus() {
    final r = _relay;
    if (r?.lastStatus == null) return;
    _relayBody = r!.lastStatus;
    _relayAt = r.lastStatusAt;
    _lastSuccess = DateTime.now();
    _lastError = null;
    _rebuildRemote();
    _set(Conn.live);
  }

  /// Rebuild the screen's state from the last relayed status, with the age of
  /// that message folded into the freshness figure. See
  /// [PanelState.fromJson]'s `extraStaleMs` for why that matters.
  void _rebuildRemote() {
    final body = _relayBody;
    final at = _relayAt;
    if (body == null || at == null) return;
    _state = PanelState.fromJson(
      body,
      link: Link.remote,
      extraStaleMs: DateTime.now().difference(at).inMilliseconds,
    );
  }

  /// Try the password the household just typed. Returns null on success, or a
  /// sentence to show them.
  Future<String?> submitPassword(String password) async {
    if (!_settings.configured) return 'The panel has not been found yet.';
    try {
      final body = await PanelApi(_settings.host!, key: password).status();
      if (!body.containsKey('person_state')) {
        return 'That is not a LifeSense panel.';
      }
    } on PanelAuthException {
      return 'That password was not accepted. It is the one set on the panel.';
    } on Object {
      return 'The panel stopped answering. Check this phone is still on the '
          'same Wi-Fi as the panel.';
    }

    // Only remembered once it has actually worked, so a mistyped password is
    // never stored and never has to be cleared.
    _settings = _settings.copyWith(key: password);
    await PanelStore.save(_settings);
    await refresh();
    _restartTimer();
    return null;
  }

  /// Forget the panel and the password. The readings go with it - none were
  /// ever stored.
  Future<void> forget() async {
    _timer?.cancel();
    _timer = null;
    await _dropRelay(); // both routes, or "forget" would only forget one
    await PanelStore.clear();
    _settings = const PanelSettings();
    _state = null;
    _config = null;
    _lastSuccess = null;
    _set(Conn.searching);
  }

  void _restartTimer() {
    _timer?.cancel();
    _timer = Timer.periodic(_period, (_) => refresh());
  }

  /// One fetch. Called on the timer, and directly after anything that changes
  /// what the panel would say.
  ///
  /// Two routes, one entry point: nothing above this line knows or cares which
  /// one is in use.
  Future<void> refresh() async {
    if (_relay != null) {
      await _refreshRemote();
    } else {
      await _refreshDirect();
    }
    _verifyAdminOnce(); // not awaited: it may take a check-in to answer
  }

  /// Is the phone on the Wi-Fi the panel was found on?
  Future<bool> _onPanelNetwork() async {
    final net = await PanelFinder.subnet();
    return net != null && (_settings.host?.startsWith(net) ?? false);
  }

  /// The Wi-Fi a scan last found nothing on, and when - so it is not scanned
  /// every twenty seconds, but IS scanned again a minute later.
  String? _scannedNet;
  DateTime? _scannedAt;
  static const _rescanMs = 60000;

  /// While remote: is the phone now on the panel's network? The panel's
  /// address, or null.
  ///
  /// Not a scan every twenty seconds - that is 254 requests, a rude thing to
  /// do to somebody's network. The remembered address is tried when the phone
  /// is on its network, which is one request. A scan happens when the phone
  /// has joined a Wi-Fi it has not looked on yet - walking into the house, or
  /// switching to the hotspot the panel is using - and again once a minute
  /// while it stays on a Wi-Fi where the panel was not found.
  Future<String?> _findHome() async {
    final net = await PanelFinder.subnet();
    if (net == null) {
      _scannedNet = null; // off Wi-Fi: the next Wi-Fi joined is worth a look
      return null;
    }
    final remembered = _settings.host;
    if (remembered != null &&
        remembered.startsWith(net) &&
        await PanelFinder.isPanel(remembered)) {
      return remembered;
    }
    // Looked here already - but not "never again". The first look often runs
    // the moment Wi-Fi comes up, while the phone is still routing through
    // mobile data, and finds nothing; with no second look the app stayed on
    // the relay beside the panel all morning (28 Sept). Once a minute.
    if (net == _scannedNet &&
        _scannedAt != null &&
        DateTime.now().difference(_scannedAt!).inMilliseconds < _rescanMs) {
      return null;
    }
    _scannedNet = net;
    _scannedAt = DateTime.now();
    final found = await PanelFinder.scan(net);
    return found.isEmpty ? null : found.first;
  }

  /// A tick while on the relay.
  ///
  /// NOTHING IS FETCHED HERE, because nothing is polled: the panel publishes
  /// and the broker pushes, so a status arrives by itself. This does the two
  /// things that still need a clock - it ages the reading on screen, and it
  /// checks whether the house is within reach again.
  Future<void> _refreshRemote() async {
    _rebuildRemote(); // the freshness figure has to keep climbing

    // Back on the panel's network? Usually one request to one address.
    final since = _lastHomeCheck == null
        ? _homeCheckMs
        : DateTime.now().difference(_lastHomeCheck!).inMilliseconds;
    if (since >= _homeCheckMs) {
      _lastHomeCheck = DateTime.now();
      final host = await _findHome();
      if (host != null) {
        // Home. Drop the relay and go back to the route that is instant,
        // private and needs no internet - without anybody being asked.
        _settings = _settings.copyWith(host: host);
        await PanelStore.save(_settings);
        await _dropRelay();
        _lastHomeCheck = null;
        await _refreshDirect();
        return;
      }
    }

    // Silent for three heartbeats. Say so, and keep the last readings on
    // screen with their age, exactly as the direct path does.
    final quiet = sinceLastReading;
    if (quiet != null && quiet.inMilliseconds > _relayGraceMs) {
      _lastError = _relay!.connected
          ? 'The panel has stopped reporting to the relay.'
          : 'This phone has lost the relay.';
      _set(Conn.lost);
    } else {
      notifyListeners(); // the age on screen still needs to tick up
    }
  }

  /// A tick on the direct path. This is the original polling loop, unchanged
  /// but for the name and for what it does when it gives up.
  Future<void> _refreshDirect() async {
    final api = _api;
    if (api == null) return;
    try {
      final body = await api.status();
      // Believe it only if it identifies itself. A remembered address can end
      // up pointing at some other device after a phone changes network, and a
      // home screen built out of a stranger's JSON would be worse than an
      // honest failure.
      if (!body.containsKey('person_state')) {
        _lastError = 'something answered, but it is not the panel';
        _set(Conn.notFound);
        return;
      }
      _state = PanelState.fromJson(body, link: Link.local);
      _lastSuccess = DateTime.now();
      _lastError = null;
      _set(Conn.live);
    } on PanelAuthException catch (e) {
      if (!e.fromPanel) {
        // Something at the remembered address refused us - but it is not the
        // panel (a router or a camera; see PanelAuthException.fromPanel).
        // Look for the real one rather than asking for a password that
        // belongs to somebody's modem.
        _lastError = 'something answered, but it is not the panel';
        await search();
        return;
      }
      // The panel is there and wants its password. Stop polling until it has
      // one, or every three seconds would cost the panel a 250 ms refusal.
      _timer?.cancel();
      _timer = null;
      _lastError = null;
      _set(Conn.needsPassword);
    } on Object catch (e) {
      _lastError = e.toString();
      // One missed poll is not a lost panel. Only say so once the panel has
      // been quiet longer than a phone takes to change access point.
      final quiet = sinceLastReading;
      if (_state == null) {
        // Never had a reading and cannot get one. This is a phone that is out
        // of the house, which is the relay's whole purpose - so offer it
        // rather than ending on an error.
        await _offerAway();
      } else if (quiet != null &&
          quiet.inMilliseconds > _graceMs &&
          !await _onPanelNetwork()) {
        // Not a hiccup: the phone is no longer on the panel's Wi-Fi at all -
        // it left the house, or went onto mobile data. Same network, direct;
        // any other network, remote. No reason to wait.
        await _offerAway();
      } else if (quiet != null && quiet.inMilliseconds > _graceMs) {
        // HAD readings and lost them. Could be a phone leaving the house, and
        // the relay would carry on where the direct path stopped - but it
        // could equally be two seconds of bad Wi-Fi in the next room, and
        // dragging somebody standing beside the panel onto an internet relay
        // would be absurd. So the relay is offered once the gap is long enough
        // to be a departure rather than a hiccup.
        if (quiet.inMilliseconds > _relayGraceMs) {
          await _offerAway();
        } else {
          _set(Conn.lost);
        }
      } else {
        notifyListeners(); // the age on screen still needs to tick up
      }
    }
  }

  /// The component register, fetched on demand by the screen that shows it.
  List<ComponentInfo>? _components;
  List<ComponentInfo>? get components => _components;

  Future<void> loadHealth() async {
    if (_relay != null) {
      final body = await _relayFetch('health');
      if (body != null) {
        _components = ((body['components'] as List?) ?? const [])
            .whereType<Map<String, dynamic>>()
            .map(ComponentInfo.fromJson)
            .toList();
      }
      notifyListeners();
      return;
    }
    final api = _api;
    if (api == null) return;
    try {
      final body = await api.health();
      _components = ((body['components'] as List?) ?? const [])
          .whereType<Map<String, dynamic>>()
          .map(ComponentInfo.fromJson)
          .toList();
      notifyListeners();
    } on Object catch (e) {
      _lastError = e.toString();
      notifyListeners();
    }
  }

  /// Ask the panel for a document over the relay - `config` or `health`.
  ///
  /// The status topic carries only what the home screen needs, and deliberately
  /// so: it is published every thirty seconds and every byte of it is a byte of
  /// somebody's mobile data. The settings and component screens want more than
  /// that, and they want it only when they are actually open - so they ask,
  /// once, rather than having it pushed at them forever.
  ///
  /// Returns null and sets [lastError] on failure, so a screen that cannot get
  /// its document says why instead of sitting empty.
  Future<Map<String, dynamic>?> _relayFetch(String what) async {
    final r = _relay;
    if (r == null) return null;
    final reply = await r.request({'do': 'get', 'what': what});
    if (reply == null) {
      _lastError = 'The panel did not answer. It may be out of contact.';
      return null;
    }
    if (reply['ok'] != true) {
      _lastError = reply['error']?.toString() ?? 'The panel refused that.';
      return null;
    }
    final doc = reply['doc'];
    if (doc is! Map<String, dynamic>) {
      _lastError = 'The panel sent an answer this app could not read.';
      return null;
    }
    _lastError = null;
    return doc;
  }

  /// Rename a remote module. Returns null on success, or a sentence to show.
  Future<String?> renameModule(int id, String name) async => _relay != null
      ? _relayChange({'do': 'node', 'node': id, 'name': name})
      : _nodeChange(() => _api!.renameNode(id, name));

  /// Forget a remote module.
  Future<String?> forgetModule(int id) async => _relay != null
      ? _relayChange({'do': 'node', 'node': id, 'action': 'forget'})
      : _nodeChange(() => _api!.forgetNode(id));

  /// One change, sent through the relay, waited for, and confirmed by the
  /// panel's own reply.
  ///
  /// NOTHING IS ASSUMED TO HAVE WORKED. The panel is not listening
  /// continuously - it cannot afford the memory - so it collects commands when
  /// it next connects, acts, and answers. [PanelMqtt.command] waits for that
  /// answer and re-sends once if none comes. What this adds is the wait
  /// afterwards: the panel republishes its status within a few seconds of any
  /// change, so pausing here means the screen redraws with the new value
  /// rather than the old one, which would look as though nothing happened.
  Future<String?> _relayChange(Map<String, dynamic> body) async {
    final problem = await _relay!.command(body);
    if (problem != null) return problem;
    await Future<void>.delayed(const Duration(seconds: 4));
    return null;
  }

  Future<String?> _nodeChange(
      Future<Map<String, dynamic>> Function() call) async {
    if (_api == null) return 'No panel is connected.';
    try {
      final reply = await call();
      // Queued means the panel accepted it but had not performed it yet - its
      // network task can be several seconds deep in a Telegram handshake. Give
      // it a moment, or the list redraws with the old name and looks ignored.
      if (reply['queued'] == true) {
        await Future<void>.delayed(const Duration(seconds: 3));
      }
      await refresh();
      return null;
    } on PanelException catch (e) {
      return e.message;
    } on Object {
      return 'The panel did not answer. Nothing was changed.';
    }
  }

  // ---- the diary ------------------------------------------------------------
  List<LogDay>? _logDays;
  List<LogDay>? get logDays => _logDays;

  LogData? _log;
  LogData? get log => _log;

  bool _loadingLog = false;
  bool get loadingLog => _loadingLog;

  /// How far through the day's readings the app is, 0 to 1 - or null while it
  /// cannot know, which is the case for the whole of the wait for a remote
  /// panel to check in. The screen draws a bar for a number and keeps the
  /// spinner going for a null, so it never shows a bar that is guessing.
  double? _logFraction;
  double? get logFraction => _logFraction;

  /// What the app is doing at this moment, in a sentence, for the line under
  /// the progress bar. A bar that sits still for twenty seconds reads as a
  /// hung app unless something beside it says why.
  String _logPhase = '';
  String get logPhase => _logPhase;

  /// The day exactly as the card holds it, kept after a remote fetch so that
  /// downloading it does not mean fetching it all over again.
  Uint8List? _logRaw;

  /// The most rows the app will hold for one day.
  ///
  /// THIS WAS 3,000 AND IT WAS CUTTING DAYS SHORT. The panel now writes a row
  /// a minute for itself and one for the ceiling module, plus every event as
  /// it happens, so a full day is nearer 4,000 rows - the largest on the card
  /// is 3,961. At 3,000 the last quarter of every full day was dropped from the
  /// charts and the table. Ten thousand leaves room for an unusually busy day
  /// and still bounds what a phone has to keep.
  static const _logRowCap = 10000;

  /// What to warn about the diary on this route, or null when there is
  /// nothing to say.
  ///
  /// THE DIARY IS CARRIED REMOTELY, compressed, and most of the wait is not
  /// the transfer. The panel only checks for requests every thirty seconds,
  /// so a request waits up to that long before anything starts; the day
  /// itself then arrives in a few seconds. Measured: 12 to 37 seconds for a
  /// whole day. The person watching the bar sit still deserves to know that
  /// is the panel's clock, not a fault.
  String? get diaryCaveat => _relay == null
      ? null
      : 'Remotely, a day takes up to half a minute. Most of that is waiting '
          'for the panel to check in; once it does, the day arrives in a few '
          'seconds.';

  Future<void> loadLogDates() async {
    if (_relay != null) {
      final body = await _relayFetch('log_dates');
      if (body != null) {
        _logDays = ((body['dates'] as List?) ?? const [])
            .whereType<Map<String, dynamic>>()
            .map(LogDay.fromJson)
            .toList()
          ..sort((a, b) => b.date.compareTo(a.date)); // newest first
      }
      notifyListeners();
      return;
    }
    final api = _api;
    if (api == null) return;
    try {
      final body = await api.logDates();
      _logDays = ((body['dates'] as List?) ?? const [])
          .whereType<Map<String, dynamic>>()
          .map(LogDay.fromJson)
          .toList()
        ..sort((a, b) => b.date.compareTo(a.date)); // newest first
      notifyListeners();
    } on Object catch (e) {
      _lastError = e.toString();
      notifyListeners();
    }
  }

  /// Set when a day could not be fetched in full, so the screen can say what
  /// happened instead of falling through to "pick a day".
  String? _logError;
  String? get logError => _logError;

  /// Fetch one day over the relay, in the chunks the panel pushes.
  ///
  /// Kept beside [loadLog] rather than folded into it because the two are not
  /// the same shape: one pulls pages and decides when to stop, the other asks
  /// once and receives. Merging them would mean a method that is half request
  /// loop and half receiver, and neither half would read as what it is.
  Future<void> _loadLogRemote(String date) async {
    _loadingLog = true;
    _logFraction = null; // nothing to measure until the panel answers
    _logPhase = 'Asking the panel for this day…';
    _logError = null;
    _log = null;
    _logRaw = null;
    _saveNote = null; // a note about another day would mislead
    notifyListeners();

    try {
      final got = await _relay!.fetchLog(
        date,
        onProgress: (got, total) {
          _logFraction = total == 0 ? null : got / total;
          notifyListeners();
        },
        onPhase: (phase) {
          _logPhase = phase;
          notifyListeners();
        },
      );
      _log = LogData(
        date: date,
        columns: got.header.split(','),
        rows: [for (final r in got.rows) r.split(',')],
        truncated: false,
      );
      _logRaw = got.raw;
    } on Object catch (e) {
      // The panel's own words where there are any - fetchLog throws the
      // sentence it was given rather than an exception type, because what the
      // panel said about why it stopped is more use than anything this layer
      // could invent.
      _logError = e.toString();
    }

    _loadingLog = false;
    notifyListeners();
  }

  /// Fetch one day, a page at a time.
  Future<void> loadLog(String date) async {
    if (_relay != null) return _loadLogRemote(date);
    final api = _api;
    if (api == null) return;

    _loadingLog = true;
    _logFraction = 0;
    _logPhase = 'Reading this day from the panel…';
    _logError = null;
    _log = null;
    _logRaw = null;
    _saveNote = null; // a note about another day would mislead
    notifyListeners();

    final rows = <List<String>>[];
    var columns = const <String>[];
    var from = 0;
    var truncated = false;

    while (true) {
      Map<String, dynamic>? page;

      // RETRY, AND KEEP WHAT WE HAVE. A day is sixteen requests, and any one
      // of them can come back 503 because taskIO happened to be holding the
      // card to flush a batch of rows. Letting one of those abort the whole
      // fetch is what left the screen saying "pick a day above" for a day that
      // had just been picked - the failure was real and completely silent.
      for (var attempt = 0; attempt < 3 && page == null; attempt++) {
        try {
          page = await api.logPage(date, from, 120);
        } on Object catch (e) {
          if (attempt == 2) _logError = e.toString();
          await Future<void>.delayed(const Duration(milliseconds: 350));
        }
      }
      if (page == null) break; // keep the rows already fetched

      if (page['header'] is String) {
        columns = (page['header'] as String).split(',');
      }
      for (final line in (page['rows'] as List?) ?? const []) {
        rows.add(line.toString().split(','));
      }
      // Every page says where the next one starts and how big the file is,
      // so the bar measures bytes read rather than guessing from row counts.
      final size = (page['bytes'] as num?)?.toInt() ?? 0;
      final next = (page['next'] as num?)?.toInt() ?? 0;
      _logFraction = size == 0 ? null : (next / size).clamp(0.0, 1.0);
      _logPhase = 'Reading this day from the panel: '
          '${rows.length} readings so far…';
      notifyListeners();

      if (rows.length >= _logRowCap) {
        truncated = true;
        break;
      }
      if (page['more'] != true) break;
      from = (page['next'] as num?)?.toInt() ?? from;
    }

    // Partial is still worth showing. A day whose last page failed is a day
    // with almost all of its readings in hand.
    _log = LogData(
        date: date,
        columns: columns,
        rows: rows,
        truncated: truncated || _logError != null);
    _loadingLog = false;
    notifyListeners();
  }

  // ---- downloading a day ------------------------------------------------------

  bool _saving = false;
  bool get saving => _saving;

  /// Progress of a download, 0 to 1, or null when there is nothing to measure.
  double? _saveFraction;
  double? get saveFraction => _saveFraction;

  /// What happened to the last download, in a sentence: where the file went,
  /// or why it did not get there.
  String? _saveNote;
  String? get saveNote => _saveNote;

  /// Put the day on screen into this phone's Downloads folder.
  ///
  /// THE FILE IS THE CARD'S OWN, BYTE FOR BYTE, on both routes. Remotely the
  /// app already holds it - the relay delivered it to draw the charts, and it
  /// was checked against its checksum on the way in. Near the panel it is
  /// fetched whole from the card, which is quick on the household's own Wi-Fi.
  /// Rebuilding it from the rows on screen would be simpler and very slightly
  /// wrong: the rows lose their line endings on the way through JSON.
  ///
  /// Returns nothing; the outcome is in [saveNote] so the screen can show it.
  Future<void> downloadLog() async {
    final log = _log;
    if (log == null || _saving) return;
    _saving = true;
    _saveFraction = null;
    _saveNote = null;
    notifyListeners();

    try {
      var bytes = _logRaw;
      if (bytes == null) {
        final api = _api;
        if (api == null) throw 'No panel is connected.';
        bytes = await api.rawLog(log.date, onProgress: (got, total) {
          _saveFraction = total <= 0 ? null : got / total;
          notifyListeners();
        });
      }
      _saveFraction = 1;
      notifyListeners();
      _saveNote = await Downloads.saveCsv('lifesense-${log.date}.csv', bytes);
    } on PanelAuthException {
      _saveNote = 'The panel asked for its password again. Nothing was saved.';
    } on Object catch (e) {
      _saveNote = 'Could not download that day: $e';
    }

    _saving = false;
    notifyListeners();
  }


  /// Fetch the parameter file for the settings screen.
  Future<void> loadConfig() async {
    if (_relay != null) {
      final doc = await _relayFetch('config');
      if (doc != null) _config = doc;
      notifyListeners();
      return;
    }
    final api = _api;
    if (api == null) return;
    try {
      _config = await api.config();
      notifyListeners();
    } on Object catch (e) {
      _lastError = e.toString();
      notifyListeners();
    }
  }

  /// Change one setting on the panel, then re-read so the screen shows what the
  /// panel actually stored rather than what was asked for. Those differ when a
  /// value is rejected, and the difference is the whole point of checking.
  ///
  /// Returns null on success, or a sentence to show the person.
  Future<String?> setConfig(String path, String value) async {
    if (_relay != null) {
      final problem =
          await _relayChange({'do': 'config', 'path': path, 'value': value});
      if (problem != null) return problem;
      await loadConfig(); // read back what the panel actually stored
      return null;
    }
    final api = _api;
    if (api == null) return 'No panel is connected.';
    try {
      final reply = await api.setConfig(path, value);
      // A queued write has not been performed yet. Give the panel a moment to
      // come round before re-reading, or the screen shows the old value and
      // looks as though the change was ignored.
      if (reply['queued'] == true) {
        await Future<void>.delayed(const Duration(seconds: 2));
      }
      await loadConfig();
      await refresh();
      return null;
    } on PanelException catch (e) {
      return e.message;
    } on Object {
      return 'The panel did not answer. The setting has not been changed.';
    }
  }

  /// The anomaly model's Retrain now and Reset learning. Returns null on
  /// success, or a sentence to show.
  Future<String?> modelAction(String action) async {
    if (_relay != null) return _relayChange({'do': 'model', 'action': action});
    final api = _api;
    if (api == null) return 'No panel is connected.';
    try {
      await api.modelAction(action);
      // The panel does it on its next pass - a re-fit takes about a tenth of
      // a second - and its status shows the result within two seconds.
      await Future<void>.delayed(const Duration(seconds: 3));
      await refresh();
      return null;
    } on PanelException catch (e) {
      return e.message;
    } on Object {
      return 'The panel did not answer. Nothing was changed.';
    }
  }

  /// Acknowledge the live alert.
  ///
  /// OVER THE RELAY THIS IS SLOW, AND THAT IS NOT HIDDEN. The panel collects
  /// commands when it next connects, so acknowledging from abroad takes up to
  /// a heartbeat to take effect; the screen waits for the panel's own reply
  /// rather than clearing itself and hoping. If somebody needs the escalation
  /// stopped NOW, Telegram reaches the same panel in a second, which is
  /// exactly why Telegram remains the way the family is told rather than a
  /// thing this app replaces.
  Future<String?> acknowledge() async {
    if (_relay != null) return _relayChange({'do': 'ack'});
    final api = _api;
    if (api == null) return 'No panel is connected.';
    try {
      await api.ack();
      await refresh();
      return null;
    } on PanelException catch (e) {
      return e.message;
    } on Object {
      return 'The panel did not answer. The alert has not been acknowledged.';
    }
  }

  // ---- administrators ---------------------------------------------------------
  //
  // TWO KINDS OF PERSON IN THIS APP, and the same two the panel has always had
  // in Telegram (manual 13.1). Everybody sees everything on Home and can answer
  // an alert. Only an administrator changes settings, renames or forgets a
  // module, reads a day other than today, or downloads one.
  //
  // THE PANEL DECIDES, NOT THIS CLASS. The role below only chooses which
  // controls to draw. Every change is sent with the stored @username and
  // password, and the panel refuses it if they are not an administrator's -
  // so a control drawn by mistake still cannot change anything.

  /// This phone's role, from the last answer the panel gave.
  AdminRole get role {
    if (_settings.adminUser.isEmpty) return AdminRole.user;
    return _settings.adminRole == 'owner' ? AdminRole.owner : AdminRole.admin;
  }

  bool get isAdmin => role != AdminRole.user;
  bool get isOwner => role == AdminRole.owner;

  /// The @username this phone is logged in as, or empty.
  String get adminUser => _settings.adminUser;

  /// Said once, when the panel no longer accepts this phone's login - so the
  /// controls disappearing is explained rather than mysterious.
  String? _adminNote;
  String? get adminNote => _adminNote;

  /// Wrong attempts at Admin Login since the app was opened.
  ///
  /// FIVE, THEN LOCKED UNTIL THE APP IS CLOSED AND OPENED AGAIN - as asked.
  /// Kept in memory on purpose: it is a demonstration of the idea, and the
  /// honest description is that restarting the app resets it. A product would
  /// count failed attempts on the panel, where restarting a phone cannot
  /// reset anything.
  int _loginFailures = 0;
  static const maxLoginAttempts = 5;
  bool get loginLocked => _loginFailures >= maxLoginAttempts;
  int get loginAttemptsLeft => maxLoginAttempts - _loginFailures;

  /// "GeraldCipriano", " @geraldcipriano " -> "@geraldcipriano", the same
  /// tidying the panel does, so what is shown matches what is stored.
  static String normaliseHandle(String h) {
    var s = h.trim().toLowerCase();
    if (s.isNotEmpty && !s.startsWith('@')) s = '@$s';
    return s;
  }

  /// Log in as an administrator. Returns null on success, or a sentence.
  ///
  /// IT TAKES EFFECT AT ONCE. The panel answers with the role, the login is
  /// stored, and every screen redraws with the administrator's controls.
  /// Only a WRONG username or password counts towards the lockout; a panel
  /// that did not answer is no evidence either way.
  Future<String?> adminLogin(String user, String pass) async {
    if (loginLocked) return _lockedMessage;
    user = normaliseHandle(user);
    pass = pass.trim();
    if (user.length < 2 || pass.isEmpty) {
      return 'Enter your Telegram username and your password.';
    }

    String role;
    try {
      if (_relay != null) {
        final r = await _relay!.request(
            {'do': 'admin', 'action': 'login', 'user': user, 'pass': pass});
        if (r == null) {
          return 'The panel did not answer. That did not count as an attempt.';
        }
        if (r['ok'] != true) return _loginFailed();
        role = (r['role'] as String?) ?? 'admin';
      } else {
        final api = _api;
        if (api == null) return 'No panel is connected.';
        role = await api.adminLogin(user, pass);
      }
    } on PanelAuthException {
      return 'The panel asked for its household password again.';
    } on PanelException {
      return _loginFailed();
    } on Object {
      return 'The panel did not answer. That did not count as an attempt.';
    }

    _settings = _settings.copyWith(
        adminUser: user, adminPass: pass, adminRole: role);
    await PanelStore.save(_settings);
    _relay
      ?..adminUser = user
      ..adminPass = pass;
    _loginFailures = 0;
    _adminVerified = true;
    _adminNote = null;
    notifyListeners();
    await loadAdmins();
    return null;
  }

  String _loginFailed() {
    _loginFailures++;
    notifyListeners();
    if (loginLocked) return _lockedMessage;
    return 'Wrong username or password. '
        '$loginAttemptsLeft attempt${loginAttemptsLeft == 1 ? '' : 's'} left.';
  }

  static const _lockedMessage = 'Too many wrong attempts. Admin Login is '
      'locked until you close the app and open it again.';

  /// Stop being an administrator on this phone. Useful for showing both
  /// views, and for handing a phone to somebody else.
  Future<void> adminLogout() async {
    _settings = _settings.copyWith(adminUser: '', adminPass: '', adminRole: '');
    await PanelStore.save(_settings);
    _relay
      ?..adminUser = ''
      ..adminPass = '';
    _admins = null;
    notifyListeners();
  }

  /// The administrators, owner first. Null until fetched.
  List<String>? _admins;
  List<String>? get admins => _admins;

  Future<void> loadAdmins() async {
    if (!isAdmin) return;
    try {
      if (_relay != null) {
        final r = await _relay!.request({'do': 'admin', 'action': 'list'});
        if (r != null && r['ok'] == true) {
          _admins = [for (final a in (r['admins'] as List? ?? const [])) '$a'];
        }
      } else {
        _admins = await _api?.adminList();
      }
    } on Object catch (e) {
      _lastError = e.toString();
    }
    notifyListeners();
  }

  /// Appoint an administrator - or give an existing one a new password.
  /// Returns null on success, or a sentence.
  Future<String?> addAdmin(String user, String pass) async {
    if (!isAdmin) return 'Only an administrator can do that.';
    user = normaliseHandle(user);
    pass = pass.trim();
    try {
      if (_relay != null) {
        final problem = await _relay!.command({
          'do': 'admin',
          'action': 'add',
          'target': user,
          'target_pass': pass,
        });
        if (problem != null) return problem;
      } else {
        final r = await _api!.adminAdd(user, pass);
        if (r['queued'] == true) {
          await Future<void>.delayed(const Duration(seconds: 2));
        }
      }
    } on PanelException catch (e) {
      return e.message;
    } on Object {
      return 'The panel did not answer. Nobody was added.';
    }
    await loadAdmins();
    return null;
  }

  /// Remove an administrator. The owner only - the panel checks that too.
  Future<String?> removeAdmin(String user) async {
    if (!isOwner) return 'Only the owner can remove an administrator.';
    try {
      if (_relay != null) {
        final problem = await _relay!
            .command({'do': 'admin', 'action': 'remove', 'target': user});
        if (problem != null) return problem;
      } else {
        final r = await _api!.adminRemove(user);
        if (r['queued'] == true) {
          await Future<void>.delayed(const Duration(seconds: 2));
        }
      }
    } on PanelException catch (e) {
      return e.message;
    } on Object {
      return 'The panel did not answer. Nobody was removed.';
    }
    await loadAdmins();
    return null;
  }

  /// Ask the panel, once per launch, whether this phone's stored login is
  /// still an administrator's.
  ///
  /// The app opens in the view it last had, so nobody waits on this. But the
  /// owner may have removed this person in the meantime, and the panel is the
  /// one that knows - so as soon as it answers, it is asked, and a refused
  /// login is dropped with a sentence saying why.
  bool _adminVerified = false;
  bool _verifying = false;

  void _verifyAdminOnce() {
    if (_adminVerified || _verifying || _conn != Conn.live) return;
    if (_settings.adminUser.isEmpty) return;
    _verifying = true;
    () async {
      try {
        String? role;
        var refused = false;
        if (_relay != null) {
          final r = await _relay!.request({
            'do': 'admin',
            'action': 'login',
            'user': _settings.adminUser,
            'pass': _settings.adminPass,
          });
          if (r != null) {
            if (r['ok'] == true) {
              role = r['role'] as String?;
            } else {
              refused = true;
            }
          }
        } else {
          try {
            role = await _api?.adminLogin(
                _settings.adminUser, _settings.adminPass);
          } on PanelAuthException {
            // The household password, not ours to judge. Try again later.
          } on PanelException {
            refused = true;
          }
        }
        if (role != null) {
          _adminVerified = true;
          if (role != _settings.adminRole) {
            _settings = _settings.copyWith(adminRole: role);
            await PanelStore.save(_settings);
            notifyListeners();
          }
        } else if (refused) {
          _adminVerified = true;
          await adminLogout();
          _adminNote = 'This phone is no longer logged in as an administrator. '
              'The owner may have removed the login, or changed its password.';
          notifyListeners();
        }
      } on Object {
        // Could not ask. The next refresh will.
      } finally {
        _verifying = false;
      }
    }();
  }

  // ---- alarm notifications on this phone ---------------------------------------
  //
  // A PHONE SETTING, NOT A PANEL SETTING, so it belongs to everybody: a user
  // who cannot change a single threshold can still choose to be notified on
  // their own phone. See alarm_watch.dart for what it is and is not.

  bool get notifyAlarms => _settings.notifyAlarms;

  /// Whether the listener is actually running right now - which can differ
  /// from [notifyAlarms] if the phone closed it. Null until checked.
  bool? _watchRunning;
  bool? get watchRunning => _watchRunning;

  /// Turn alarm notifications on or off. Returns null on success, or a
  /// sentence saying what stood in the way.
  Future<String?> setNotifyAlarms(bool on) async {
    final problem = on ? await AlarmWatch.start() : null;
    if (!on) await AlarmWatch.stop();
    // Only remembered as on if it actually started, so the switch never shows
    // a promise the phone is not keeping.
    _settings = _settings.copyWith(notifyAlarms: on && problem == null);
    await PanelStore.save(_settings);
    _watchRunning = await AlarmWatch.isRunning;
    notifyListeners();
    return problem;
  }

  /// On every launch: if the person wanted notifications and the phone has
  /// closed the listener since, start it again. Opening the app is the one
  /// moment the app is sure to be allowed to.
  Future<void> _ensureAlarmWatch() async {
    try {
      _watchRunning = await AlarmWatch.isRunning;
      if (_settings.notifyAlarms && _watchRunning != true) {
        await AlarmWatch.start();
        _watchRunning = await AlarmWatch.isRunning;
      }
      notifyListeners();
    } on Object {
      // Not on Android, or the plugin is unavailable - the switch will say so.
    }
  }

  void _set(Conn c) {
    _conn = c;
    notifyListeners();
  }

  @override
  void dispose() {
    _timer?.cancel();
    // The relay holds a TLS socket. Dropping the controller without closing it
    // leaves the broker with a client it thinks is still there, which on a
    // free tier's connection allowance is not a free mistake to make.
    _relay?.disconnect();
    super.dispose();
  }
}
