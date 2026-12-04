const { createHttpError } = require('./http');

const MAX_BIO_SLOTS = 5;
const MAX_SAMPLES_PER_MODALITY = 5;
const MIN_VECTOR_DIM = 16;
const MAX_VECTOR_DIM = 1024;

const normalizeVector = (arr) => {
    let normSq = 0;
    const out = new Array(arr.length);
    for (let i = 0; i < arr.length; i += 1) {
        const val = Number(arr[i]);
        if (!Number.isFinite(val)) {
            throw createHttpError(400, 'Vector sinh trắc học chứa giá trị không hợp lệ');
        }
        out[i] = val;
        normSq += val * val;
    }
    if (normSq <= 1e-12) {
        throw createHttpError(400, 'Vector sinh trắc học rỗng (norm bằng 0)');
    }
    const invNorm = 1 / Math.sqrt(normSq);
    for (let i = 0; i < out.length; i += 1) {
        out[i] = Math.round(out[i] * invNorm * 1e6) / 1e6;
    }
    return out;
};

const encodeFloat32Base64 = (vec) => {
    if (!Array.isArray(vec) || vec.length < MIN_VECTOR_DIM || vec.length > MAX_VECTOR_DIM) {
        throw createHttpError(400, 'Kích thước vector không hợp lệ');
    }
    const f32 = new Float32Array(vec.length);
    for (let i = 0; i < vec.length; i += 1) {
        const val = Number(vec[i]);
        if (!Number.isFinite(val)) throw createHttpError(400, 'Phần tử vector không hợp lệ');
        f32[i] = val;
    }
    return Buffer.from(f32.buffer, f32.byteOffset, f32.byteLength).toString('base64');
};

const decodeFloat32Base64 = (b64, expectedDim = null) => {
    if (typeof b64 !== 'string' || !b64.trim()) {
        throw createHttpError(400, 'Chuỗi vector base64 không hợp lệ');
    }
    const cleaned = b64.trim();
    const buf = Buffer.from(cleaned, 'base64');
    if (buf.length === 0 || buf.length % 4 !== 0) {
        throw createHttpError(400, 'Độ dài dữ liệu Float32 base64 không hợp lệ');
    }
    const dim = buf.length / 4;
    if (dim < MIN_VECTOR_DIM || dim > MAX_VECTOR_DIM) {
        throw createHttpError(400, `Số chiều vector (${dim}) vượt quá phạm vi cho phép`);
    }
    if (expectedDim !== null && dim !== expectedDim) {
        throw createHttpError(400, `Số chiều vector (${dim}) không khớp (${expectedDim})`);
    }
    const view = new DataView(buf.buffer, buf.byteOffset, buf.byteLength);
    const arr = new Array(dim);
    for (let i = 0; i < dim; i += 1) {
        arr[i] = view.getFloat32(i * 4, true);
    }
    return normalizeVector(arr);
};

const validateVectorList = (vectors, modality = 'biometric') => {
    if (vectors === undefined || vectors === null) return [];
    if (!Array.isArray(vectors)) {
        throw createHttpError(400, `Danh sách mẫu ${modality} phải là mảng`);
    }
    if (vectors.length > MAX_SAMPLES_PER_MODALITY) {
        throw createHttpError(400, `Mỗi loại chỉ lưu tối đa ${MAX_SAMPLES_PER_MODALITY} mẫu`);
    }
    if (vectors.length === 0) return [];

    let expectedDim = null;
    const normalized = [];
    for (const item of vectors) {
        let vec;
        if (typeof item === 'string') {
            vec = decodeFloat32Base64(item, expectedDim);
        } else if (Array.isArray(item)) {
            if (item.length < MIN_VECTOR_DIM || item.length > MAX_VECTOR_DIM) {
                throw createHttpError(400, `Số chiều vector ${modality} không hợp lệ (${item.length})`);
            }
            if (expectedDim !== null && item.length !== expectedDim) {
                throw createHttpError(400, `Các mẫu ${modality} phải có cùng số chiều`);
            }
            vec = normalizeVector(item);
        } else {
            throw createHttpError(400, `Định dạng mẫu vector ${modality} không hợp lệ`);
        }
        expectedDim = vec.length;
        normalized.push(vec);
    }

    return normalized;
};

const parseSingleVectorPayload = ({ vector, vector_b64: vectorB64, dim }) => {
    const expectedDim = dim === undefined || dim === null ? null : Number(dim);
    if (expectedDim !== null && (!Number.isInteger(expectedDim) || expectedDim < MIN_VECTOR_DIM || expectedDim > MAX_VECTOR_DIM)) {
        throw createHttpError(400, 'dim của vector không hợp lệ');
    }
    if (typeof vectorB64 === 'string' && vectorB64.trim()) {
        return decodeFloat32Base64(vectorB64, expectedDim);
    }
    if (Array.isArray(vector)) {
        if (vector.length < MIN_VECTOR_DIM || vector.length > MAX_VECTOR_DIM) {
            throw createHttpError(400, 'Kích thước vector không hợp lệ');
        }
        if (expectedDim !== null && vector.length !== expectedDim) {
            throw createHttpError(400, 'Kích thước vector không khớp với dim');
        }
        return normalizeVector(vector);
    }
    throw createHttpError(400, 'Thiếu dữ liệu vector hoặc vector_b64');
};

module.exports = {
    MAX_BIO_SLOTS,
    MAX_SAMPLES_PER_MODALITY,
    MIN_VECTOR_DIM,
    MAX_VECTOR_DIM,
    normalizeVector,
    encodeFloat32Base64,
    decodeFloat32Base64,
    validateVectorList,
    parseSingleVectorPayload
};
