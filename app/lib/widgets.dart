/// The small pieces every screen is built from.
///
/// Kept together so that "a card" means exactly one thing across the app. The
/// alternative - each screen rolling its own container - is how padding and
/// radii drift apart between screens that were meant to match.
library;

import 'package:flutter/cupertino.dart';

import 'theme.dart';

/// Padding for a tab page's scrolling content.
///
/// THE BOTTOM NUMBER IS THE ONE THAT MATTERS, AND IT IS EASY TO GET WRONG.
///
/// The tab bar is drawn OVER the pages rather than above them - that is what
/// gives the iOS look of content sliding under a translucent bar. A list that
/// ignores its height scrolls the final item underneath it, where it can be
/// neither read nor tapped, and no amount of scrolling brings it back.
///
/// `underTabBar: false` is for a screen pushed OVER the bar, where that space
/// is not taken and reserving it would leave a gap.
///
/// The first build on a real phone did exactly this: the "Preview the alarm
/// state" button at the foot of the home screen was unreachable. The cause was
/// wrapping each page in `SafeArea(bottom: false)`, which was right - the page
/// SHOULD paint under the bar - and then not adding the inset back as padding,
/// which was wrong.
///
/// Reading it from MediaQuery rather than hard-coding a number matters too: the
/// inset includes the phone's own gesture bar, which differs between handsets.
EdgeInsets lsPagePadding(BuildContext context, {bool underTabBar = true}) =>
    EdgeInsets.fromLTRB(
      LsSizes.pagePad,
      LsSizes.topPad,
      LsSizes.pagePad,
      MediaQuery.of(context).padding.bottom +
          (underTabBar ? LsSizes.tabBarHeight : 0) +
          LsSizes.bottomPad,
    );

/// A white rounded panel on the grouped background. The iOS inset-grouped
/// look: content floats on a tinted ground rather than sitting in full-width
/// bands.
class LsCard extends StatelessWidget {
  const LsCard({super.key, required this.child, this.padding, this.color});

  final Widget child;
  final EdgeInsets? padding;

  /// White unless given a reason not to be. Used for the tinted banners that
  /// carry a problem the household has to read, where a white card would let
  /// the message sit in the page as though it were ordinary content.
  final Color? color;

  @override
  Widget build(BuildContext context) {
    return Container(
      width: double.infinity,
      padding: padding ?? const EdgeInsets.all(20),
      decoration: BoxDecoration(
        color: color ?? LsColors.card,
        borderRadius: BorderRadius.circular(LsSizes.cardRadius),
      ),
      child: child,
    );
  }
}

/// A row whose value sits BELOW the title and subtitle rather than beside them.
///
/// WHY THIS EXISTS
/// [LsRow] puts the value on the right, which is right for "Volume  25 / 30".
/// It is wrong when the subtitle is a sentence: the two collide, and on a phone
/// the value ends up wedged against the last word of the explanation. Read on a
/// real screen it looked like a typesetting accident. Here the explanation gets
/// the width it needs and the value gets its own line underneath.
class LsStackedRow extends StatelessWidget {
  const LsStackedRow({
    super.key,
    required this.title,
    required this.value,
    this.subtitle,
    this.valueColor,
    this.onTap,
  });

  final String title;
  final String value;
  final String? subtitle;
  final Color? valueColor;
  final VoidCallback? onTap;

  @override
  Widget build(BuildContext context) {
    final content = Padding(
      padding: const EdgeInsets.fromLTRB(18, 13, 18, 13),
      child: Row(
        children: [
          Expanded(
            child: Column(
              crossAxisAlignment: CrossAxisAlignment.start,
              mainAxisSize: MainAxisSize.min,
              children: [
                Text(title, style: LsType.rowStrong),
                if (subtitle != null) ...[
                  const SizedBox(height: 2),
                  Text(subtitle!, style: LsType.caption),
                ],
                const SizedBox(height: 5),
                Text(value,
                    style: LsType.value.copyWith(
                        color: valueColor ?? LsColors.text,
                        fontWeight: FontWeight.w600)),
              ],
            ),
          ),
          if (onTap != null)
            const Icon(CupertinoIcons.chevron_right,
                size: 15, color: LsColors.chevron),
        ],
      ),
    );

    if (onTap == null) return content;
    return CupertinoButton(
      padding: EdgeInsets.zero,
      minimumSize: const Size(0, LsSizes.minTouch),
      onPressed: onTap,
      child: content,
    );
  }
}

/// Stops an ancestor [PageView] stealing a horizontal gesture from a control.
///
/// THE BUG THIS FIXES, because it produced two symptoms that looked unrelated.
/// The tabs are pages of a PageView, which watches for horizontal drags. A
/// CupertinoSwitch is tapped, but a tap that drifts a couple of pixels sideways
/// is a drag - and the PageView won that contest, so the switch never fired and
/// the page slid instead. The volume slider lost the same fight every time,
/// which is why dragging the knob moved the page.
///
/// Claiming the horizontal drag here, deeper in the tree than the PageView,
/// settles it: the control gets the gesture. Switches are tapped rather than
/// dragged, so eating the drag outright costs nothing. A slider needs the drag
/// itself, so it uses [onDragging] to tell the tab shell to stop scrolling for
/// the duration instead.
class LsNoSwipe extends StatelessWidget {
  const LsNoSwipe({super.key, required this.child, this.onDragging});

  final Widget child;

  /// Called with true when a horizontal drag starts on this control and false
  /// when it ends. Used by the slider; switches leave it null.
  final ValueChanged<bool>? onDragging;

  @override
  Widget build(BuildContext context) {
    return GestureDetector(
      behavior: HitTestBehavior.deferToChild,
      // Empty handlers are the point: registering a horizontal drag recognizer
      // here is what enters the arena against the PageView.
      onHorizontalDragStart: (_) => onDragging?.call(true),
      onHorizontalDragUpdate: (_) {},
      onHorizontalDragEnd: (_) => onDragging?.call(false),
      onHorizontalDragCancel: () => onDragging?.call(false),
      child: child,
    );
  }
}

/// A card that holds rows rather than free content, with separators between
/// them. `clipBehavior` matters: without it a row's tap highlight paints over
/// the rounded corner.
class LsRowCard extends StatelessWidget {
  const LsRowCard({super.key, required this.children});

  final List<Widget> children;

  @override
  Widget build(BuildContext context) {
    final rows = <Widget>[];
    for (var i = 0; i < children.length; i++) {
      if (i > 0) {
        // The separator stops short of the left edge, as iOS does. It reads as
        // a division between rows rather than a line across the card.
        rows.add(const Padding(
          padding: EdgeInsets.only(left: 18),
          child: SizedBox(height: 1, child: ColoredBox(color: LsColors.separator)),
        ));
      }
      rows.add(children[i]);
    }
    return Container(
      width: double.infinity,
      clipBehavior: Clip.antiAlias,
      decoration: BoxDecoration(
        color: LsColors.card,
        borderRadius: BorderRadius.circular(LsSizes.rowRadius),
      ),
      child: Column(mainAxisSize: MainAxisSize.min, children: rows),
    );
  }
}

/// One tappable row: optional leading icon, a title, an optional subtitle, an
/// optional trailing widget, and a chevron when it leads somewhere.
class LsRow extends StatelessWidget {
  const LsRow({
    super.key,
    required this.title,
    this.subtitle,
    this.leading,
    this.trailing,
    this.value,
    this.onTap,
  });

  final String title;
  final String? subtitle;
  final Widget? leading;
  final Widget? trailing;
  final String? value;
  final VoidCallback? onTap;

  @override
  Widget build(BuildContext context) {
    final content = Padding(
      padding: const EdgeInsets.symmetric(horizontal: 18, vertical: 13),
      child: Row(
        children: [
          if (leading != null) ...[leading!, const SizedBox(width: 12)],
          Expanded(
            child: Column(
              crossAxisAlignment: CrossAxisAlignment.start,
              mainAxisSize: MainAxisSize.min,
              children: [
                Text(title, style: LsType.rowStrong),
                if (subtitle != null) ...[
                  const SizedBox(height: 1),
                  Text(subtitle!, style: LsType.caption),
                ],
              ],
            ),
          ),
          if (value != null) Text(value!, style: LsType.value),
          if (trailing != null) ...[const SizedBox(width: 8), trailing!],
          if (onTap != null) ...[
            const SizedBox(width: 7),
            const Icon(CupertinoIcons.chevron_right,
                size: 15, color: LsColors.chevron),
          ],
        ],
      ),
    );

    if (onTap == null) {
      return ConstrainedBox(
        constraints: const BoxConstraints(minHeight: LsSizes.minTouch),
        child: content,
      );
    }
    return CupertinoButton(
      padding: EdgeInsets.zero,
      minimumSize: const Size(0, LsSizes.minTouch),
      onPressed: onTap,
      child: ConstrainedBox(
        constraints: const BoxConstraints(minHeight: LsSizes.minTouch),
        child: content,
      ),
    );
  }
}

/// A rounded status chip: a dot and a word. Used for "All is well", "Online",
/// "Heat warning" - anywhere a state needs to be readable at a glance without
/// reading a sentence.
class LsChip extends StatelessWidget {
  const LsChip({
    super.key,
    required this.label,
    required this.color,
    required this.background,
    this.dot = true,
    this.icon,
  });

  final String label;
  final Color color;
  final Color background;
  final bool dot;
  final IconData? icon;

  @override
  Widget build(BuildContext context) {
    return Container(
      padding: const EdgeInsets.symmetric(horizontal: 11, vertical: 6),
      decoration: BoxDecoration(
        color: background,
        borderRadius: BorderRadius.circular(999),
      ),
      child: Row(
        mainAxisSize: MainAxisSize.min,
        children: [
          if (icon != null)
            Icon(icon, size: 13, color: color)
          else if (dot)
            Container(
              width: 8,
              height: 8,
              decoration: BoxDecoration(
                color: color,
                borderRadius: BorderRadius.circular(999),
              ),
            ),
          const SizedBox(width: 6),
          Text(label,
              style: TextStyle(
                  fontSize: 12, fontWeight: FontWeight.w600, color: color)),
        ],
      ),
    );
  }
}

/// One of the three small cards on the home screen: a label on top and the
/// value beneath it.
///
/// The label comes first deliberately. A caregiver glancing at the phone needs
/// to know WHICH circuit or door is being described before the value means
/// anything - "Open" on its own is not information.
class LsStatCard extends StatelessWidget {
  const LsStatCard({
    super.key,
    required this.icon,
    required this.label,
    required this.value,
    required this.valueColor,
  });

  final IconData icon;
  final String label;
  final String value;
  final Color valueColor;

  @override
  Widget build(BuildContext context) {
    return Expanded(
      child: Container(
        padding: const EdgeInsets.symmetric(horizontal: 12, vertical: 13),
        decoration: BoxDecoration(
          color: LsColors.card,
          borderRadius: BorderRadius.circular(LsSizes.rowRadius),
        ),
        child: Column(
          crossAxisAlignment: CrossAxisAlignment.start,
          mainAxisSize: MainAxisSize.min,
          children: [
            // Grey, so the coloured value is what the eye lands on.
            Icon(icon, size: 17, color: LsColors.tertiary),
            const SizedBox(height: 7),
            Text(label,
                style: const TextStyle(
                    fontSize: 11.5,
                    fontWeight: FontWeight.w600,
                    color: LsColors.text,
                    height: 1.25)),
            const SizedBox(height: 3),
            Text(value,
                style: TextStyle(
                    fontSize: 15,
                    fontWeight: FontWeight.w700,
                    letterSpacing: -0.2,
                    color: valueColor)),
          ],
        ),
      ),
    );
  }
}

/// A small all-caps heading above a group, as iOS uses between sections.
class LsSectionLabel extends StatelessWidget {
  const LsSectionLabel(this.text, {super.key});

  final String text;

  @override
  Widget build(BuildContext context) {
    return Padding(
      padding: const EdgeInsets.only(left: 4, bottom: 8, top: 4),
      child: Text(text.toUpperCase(),
          style: const TextStyle(
              fontSize: 11,
              fontWeight: FontWeight.w700,
              color: LsColors.secondary,
              letterSpacing: 0.8)),
    );
  }
}

/// The screen title, with an optional chip on the right.
class LsTitle extends StatelessWidget {
  const LsTitle({
    super.key,
    required this.title,
    this.subtitle,
    this.trailing,
    this.titleWidget,
  });

  final String title;
  final String? subtitle;
  final Widget? trailing;

  /// Drawn in place of the title text when given - the Home screen's logo.
  /// [title] is still required: it becomes what a screen reader announces,
  /// since a picture of a word has no words in it.
  final Widget? titleWidget;

  @override
  Widget build(BuildContext context) {
    return Row(
      // Aligned to the TOP, so a trailing chip sits beside the title itself.
      // It was aligned to the bottom, which put the chip level with the
      // subtitle and made it read as a label on the subtitle rather than a
      // verdict on the screen.
      crossAxisAlignment: CrossAxisAlignment.start,
      children: [
        Expanded(
          child: Column(
            crossAxisAlignment: CrossAxisAlignment.start,
            mainAxisSize: MainAxisSize.min,
            children: [
              titleWidget == null
                  ? Text(title, style: LsType.largeTitle)
                  // Its own node (container), so the name is not merged into
                  // the subtitle's; the picture underneath is excluded, so a
                  // screen reader says "LifeSense" once rather than "image".
                  : Semantics(
                      container: true,
                      header: true,
                      label: title,
                      child: ExcludeSemantics(child: titleWidget!),
                    ),
              if (subtitle != null) ...[
                const SizedBox(height: 3),
                Text(subtitle!,
                    style: const TextStyle(
                        fontSize: 13,
                        fontWeight: FontWeight.w400,
                        color: LsColors.secondary)),
              ],
            ],
          ),
        ),
        // Nudged down to sit optically centred on the title's cap height
        // rather than on its line box, which sits high.
        if (trailing != null)
          Padding(padding: const EdgeInsets.only(top: 5), child: trailing!),
      ],
    );
  }
}
