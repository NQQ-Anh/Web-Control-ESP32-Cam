const test = require('node:test');
const assert = require('node:assert/strict');
const {
    normalizeVector,
    encodeFloat32Base64,
    decodeFloat32Base64,
    validateVectorList,
    parseSingleVectorPayload
} = require('../src/utils/biometricVectors');

test('biometricVectors normalizes vectors and preserves float32 base64 round-trip', () => {
    const raw = Array.from({ length: 160 }, (_, idx) => (idx % 7) - 3);
    const norm = normalizeVector(raw);
    const mag = Math.sqrt(norm.reduce((sum, v) => sum + v * v, 0));
    assert.ok(Math.abs(mag - 1) < 1e-4);

    const b64 = encodeFloat32Base64(norm);
    const decoded = decodeFloat32Base64(b64, 160);
    assert.equal(decoded.length, 160);
    for (let i = 0; i < 160; i += 1) {
        assert.ok(Math.abs(decoded[i] - norm[i]) < 1e-5);
    }
});

test('validateVectorList enforces sample cap, dimension consistency, and rejects zero vectors', () => {
    const sample1 = Array.from({ length: 64 }, (_, i) => i + 1);
    const sample2 = Array.from({ length: 64 }, (_, i) => (i % 5) + 0.5);
    const list = validateVectorList([sample1, encodeFloat32Base64(sample2)], 'palm');
    assert.equal(list.length, 2);
    assert.equal(list[0].length, 64);
    assert.equal(list[1].length, 64);

    assert.throws(
        () => validateVectorList([sample1, sample1, sample1, sample1, sample1, sample1], 'face'),
        { statusCode: 400 }
    );
    assert.throws(
        () => validateVectorList([sample1, Array.from({ length: 32 }, () => 1)], 'palm'),
        { statusCode: 400 }
    );
    assert.throws(
        () => validateVectorList([Array.from({ length: 32 }, () => 0)], 'face'),
        { statusCode: 400 }
    );
});

test('parseSingleVectorPayload accepts array or base64 vector and validates dim', () => {
    const v = Array.from({ length: 32 }, (_, i) => i + 1);
    const parsedFromArray = parseSingleVectorPayload({ vector: v, dim: 32 });
    assert.equal(parsedFromArray.length, 32);

    const parsedFromB64 = parseSingleVectorPayload({ vector_b64: encodeFloat32Base64(parsedFromArray), dim: 32 });
    assert.equal(parsedFromB64.length, 32);

    assert.throws(() => parseSingleVectorPayload({ vector: v, dim: 64 }), { statusCode: 400 });
});
