import 'package:flutter_test/flutter_test.dart';
import 'package:pikapika/basic/config/IsPro.dart';

void main() {
  test('pro features stay unlocked without power', () {
    expect(isPro, isTrue);
  });
}
