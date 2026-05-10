#include "md5.h"
#include <iomanip>
#include <assert.h>
#include <chrono>
#include <cstdint>

#if defined(__aarch64__) || defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#define MD5_HAS_NEON 1
#endif

using namespace std;
using namespace chrono;

#if defined(__GNUC__) || defined(__clang__)
#define MD5_ALWAYS_INLINE inline __attribute__((always_inline))
#else
#define MD5_ALWAYS_INLINE inline
#endif

static MD5_ALWAYS_INLINE bit32 SwapEndian32(bit32 value)
{
	return ((value & 0xff) << 24) |
		   ((value & 0xff00) << 8) |
		   ((value & 0xff0000) >> 8) |
		   ((value & 0xff000000) >> 24);
}

#if defined(MD5_HAS_NEON)
static volatile bit32 md5_discard_sink = 0;

static MD5_ALWAYS_INLINE uint32_t LoadPaddedByte(const char *data, size_t length, size_t pos)
{
	if (pos < length)
	{
		return static_cast<unsigned char>(data[pos]);
	}
	return pos == length ? 0x80u : 0u;
}

static MD5_ALWAYS_INLINE uint32_t LoadPaddedWordLE(const string &input, int word)
{
	const size_t length = input.size();
	if (word == 14)
	{
		return static_cast<uint32_t>(length * 8);
	}
	if (word == 15)
	{
		return 0;
	}

	const char *data = input.data();
	const size_t base = static_cast<size_t>(word) * 4;
	return LoadPaddedByte(data, length, base) |
		   (LoadPaddedByte(data, length, base + 1) << 8) |
		   (LoadPaddedByte(data, length, base + 2) << 16) |
		   (LoadPaddedByte(data, length, base + 3) << 24);
}

static MD5_ALWAYS_INLINE uint32x4_t Set4(uint32_t v0, uint32_t v1, uint32_t v2, uint32_t v3)
{
	uint32x4_t result = vdupq_n_u32(v0);
	result = vsetq_lane_u32(v1, result, 1);
	result = vsetq_lane_u32(v2, result, 2);
	result = vsetq_lane_u32(v3, result, 3);
	return result;
}

template <int S>
static MD5_ALWAYS_INLINE uint32x4_t RotateLeft32(uint32x4_t x)
{
	return vorrq_u32(vshlq_n_u32(x, S), vshrq_n_u32(x, 32 - S));
}

static MD5_ALWAYS_INLINE uint32x4_t F4(uint32x4_t x, uint32x4_t y, uint32x4_t z)
{
	return vorrq_u32(vandq_u32(x, y), vbicq_u32(z, x));
}

static MD5_ALWAYS_INLINE uint32x4_t G4(uint32x4_t x, uint32x4_t y, uint32x4_t z)
{
	return vorrq_u32(vandq_u32(x, z), vbicq_u32(y, z));
}

static MD5_ALWAYS_INLINE uint32x4_t H4(uint32x4_t x, uint32x4_t y, uint32x4_t z)
{
	return veorq_u32(veorq_u32(x, y), z);
}

static MD5_ALWAYS_INLINE uint32x4_t I4(uint32x4_t x, uint32x4_t y, uint32x4_t z)
{
	return veorq_u32(y, vorrq_u32(x, vmvnq_u32(z)));
}

template <int S>
static MD5_ALWAYS_INLINE void FF4(uint32x4_t &a, uint32x4_t b, uint32x4_t c, uint32x4_t d, uint32x4_t x, uint32_t ac)
{
	a = vaddq_u32(a, vaddq_u32(F4(b, c, d), vaddq_u32(x, vdupq_n_u32(ac))));
	a = RotateLeft32<S>(a);
	a = vaddq_u32(a, b);
}

template <int S>
static MD5_ALWAYS_INLINE void GG4(uint32x4_t &a, uint32x4_t b, uint32x4_t c, uint32x4_t d, uint32x4_t x, uint32_t ac)
{
	a = vaddq_u32(a, vaddq_u32(G4(b, c, d), vaddq_u32(x, vdupq_n_u32(ac))));
	a = RotateLeft32<S>(a);
	a = vaddq_u32(a, b);
}

template <int S>
static MD5_ALWAYS_INLINE void HH4(uint32x4_t &a, uint32x4_t b, uint32x4_t c, uint32x4_t d, uint32x4_t x, uint32_t ac)
{
	a = vaddq_u32(a, vaddq_u32(H4(b, c, d), vaddq_u32(x, vdupq_n_u32(ac))));
	a = RotateLeft32<S>(a);
	a = vaddq_u32(a, b);
}

template <int S>
static MD5_ALWAYS_INLINE void II4(uint32x4_t &a, uint32x4_t b, uint32x4_t c, uint32x4_t d, uint32x4_t x, uint32_t ac)
{
	a = vaddq_u32(a, vaddq_u32(I4(b, c, d), vaddq_u32(x, vdupq_n_u32(ac))));
	a = RotateLeft32<S>(a);
	a = vaddq_u32(a, b);
}

static MD5_ALWAYS_INLINE void MD5Hash4Short(const string *inputs, array<bit32, 4> *states)
{
	uint32x4_t x0 = Set4(LoadPaddedWordLE(inputs[0], 0), LoadPaddedWordLE(inputs[1], 0), LoadPaddedWordLE(inputs[2], 0), LoadPaddedWordLE(inputs[3], 0));
	uint32x4_t x1 = Set4(LoadPaddedWordLE(inputs[0], 1), LoadPaddedWordLE(inputs[1], 1), LoadPaddedWordLE(inputs[2], 1), LoadPaddedWordLE(inputs[3], 1));
	uint32x4_t x2 = Set4(LoadPaddedWordLE(inputs[0], 2), LoadPaddedWordLE(inputs[1], 2), LoadPaddedWordLE(inputs[2], 2), LoadPaddedWordLE(inputs[3], 2));
	uint32x4_t x3 = Set4(LoadPaddedWordLE(inputs[0], 3), LoadPaddedWordLE(inputs[1], 3), LoadPaddedWordLE(inputs[2], 3), LoadPaddedWordLE(inputs[3], 3));
	uint32x4_t x4 = Set4(LoadPaddedWordLE(inputs[0], 4), LoadPaddedWordLE(inputs[1], 4), LoadPaddedWordLE(inputs[2], 4), LoadPaddedWordLE(inputs[3], 4));
	uint32x4_t x5 = Set4(LoadPaddedWordLE(inputs[0], 5), LoadPaddedWordLE(inputs[1], 5), LoadPaddedWordLE(inputs[2], 5), LoadPaddedWordLE(inputs[3], 5));
	uint32x4_t x6 = Set4(LoadPaddedWordLE(inputs[0], 6), LoadPaddedWordLE(inputs[1], 6), LoadPaddedWordLE(inputs[2], 6), LoadPaddedWordLE(inputs[3], 6));
	uint32x4_t x7 = Set4(LoadPaddedWordLE(inputs[0], 7), LoadPaddedWordLE(inputs[1], 7), LoadPaddedWordLE(inputs[2], 7), LoadPaddedWordLE(inputs[3], 7));
	uint32x4_t x8 = Set4(LoadPaddedWordLE(inputs[0], 8), LoadPaddedWordLE(inputs[1], 8), LoadPaddedWordLE(inputs[2], 8), LoadPaddedWordLE(inputs[3], 8));
	uint32x4_t x9 = Set4(LoadPaddedWordLE(inputs[0], 9), LoadPaddedWordLE(inputs[1], 9), LoadPaddedWordLE(inputs[2], 9), LoadPaddedWordLE(inputs[3], 9));
	uint32x4_t x10 = Set4(LoadPaddedWordLE(inputs[0], 10), LoadPaddedWordLE(inputs[1], 10), LoadPaddedWordLE(inputs[2], 10), LoadPaddedWordLE(inputs[3], 10));
	uint32x4_t x11 = Set4(LoadPaddedWordLE(inputs[0], 11), LoadPaddedWordLE(inputs[1], 11), LoadPaddedWordLE(inputs[2], 11), LoadPaddedWordLE(inputs[3], 11));
	uint32x4_t x12 = Set4(LoadPaddedWordLE(inputs[0], 12), LoadPaddedWordLE(inputs[1], 12), LoadPaddedWordLE(inputs[2], 12), LoadPaddedWordLE(inputs[3], 12));
	uint32x4_t x13 = Set4(LoadPaddedWordLE(inputs[0], 13), LoadPaddedWordLE(inputs[1], 13), LoadPaddedWordLE(inputs[2], 13), LoadPaddedWordLE(inputs[3], 13));
	uint32x4_t x14 = Set4(LoadPaddedWordLE(inputs[0], 14), LoadPaddedWordLE(inputs[1], 14), LoadPaddedWordLE(inputs[2], 14), LoadPaddedWordLE(inputs[3], 14));
	uint32x4_t x15 = vdupq_n_u32(0);

	uint32x4_t a0 = vdupq_n_u32(0x67452301);
	uint32x4_t b0 = vdupq_n_u32(0xefcdab89);
	uint32x4_t c0 = vdupq_n_u32(0x98badcfe);
	uint32x4_t d0 = vdupq_n_u32(0x10325476);
	uint32x4_t a = a0, b = b0, c = c0, d = d0;

	FF4<s11>(a, b, c, d, x0, 0xd76aa478);
	FF4<s12>(d, a, b, c, x1, 0xe8c7b756);
	FF4<s13>(c, d, a, b, x2, 0x242070db);
	FF4<s14>(b, c, d, a, x3, 0xc1bdceee);
	FF4<s11>(a, b, c, d, x4, 0xf57c0faf);
	FF4<s12>(d, a, b, c, x5, 0x4787c62a);
	FF4<s13>(c, d, a, b, x6, 0xa8304613);
	FF4<s14>(b, c, d, a, x7, 0xfd469501);
	FF4<s11>(a, b, c, d, x8, 0x698098d8);
	FF4<s12>(d, a, b, c, x9, 0x8b44f7af);
	FF4<s13>(c, d, a, b, x10, 0xffff5bb1);
	FF4<s14>(b, c, d, a, x11, 0x895cd7be);
	FF4<s11>(a, b, c, d, x12, 0x6b901122);
	FF4<s12>(d, a, b, c, x13, 0xfd987193);
	FF4<s13>(c, d, a, b, x14, 0xa679438e);
	FF4<s14>(b, c, d, a, x15, 0x49b40821);

	GG4<s21>(a, b, c, d, x1, 0xf61e2562);
	GG4<s22>(d, a, b, c, x6, 0xc040b340);
	GG4<s23>(c, d, a, b, x11, 0x265e5a51);
	GG4<s24>(b, c, d, a, x0, 0xe9b6c7aa);
	GG4<s21>(a, b, c, d, x5, 0xd62f105d);
	GG4<s22>(d, a, b, c, x10, 0x2441453);
	GG4<s23>(c, d, a, b, x15, 0xd8a1e681);
	GG4<s24>(b, c, d, a, x4, 0xe7d3fbc8);
	GG4<s21>(a, b, c, d, x9, 0x21e1cde6);
	GG4<s22>(d, a, b, c, x14, 0xc33707d6);
	GG4<s23>(c, d, a, b, x3, 0xf4d50d87);
	GG4<s24>(b, c, d, a, x8, 0x455a14ed);
	GG4<s21>(a, b, c, d, x13, 0xa9e3e905);
	GG4<s22>(d, a, b, c, x2, 0xfcefa3f8);
	GG4<s23>(c, d, a, b, x7, 0x676f02d9);
	GG4<s24>(b, c, d, a, x12, 0x8d2a4c8a);

	HH4<s31>(a, b, c, d, x5, 0xfffa3942);
	HH4<s32>(d, a, b, c, x8, 0x8771f681);
	HH4<s33>(c, d, a, b, x11, 0x6d9d6122);
	HH4<s34>(b, c, d, a, x14, 0xfde5380c);
	HH4<s31>(a, b, c, d, x1, 0xa4beea44);
	HH4<s32>(d, a, b, c, x4, 0x4bdecfa9);
	HH4<s33>(c, d, a, b, x7, 0xf6bb4b60);
	HH4<s34>(b, c, d, a, x10, 0xbebfbc70);
	HH4<s31>(a, b, c, d, x13, 0x289b7ec6);
	HH4<s32>(d, a, b, c, x0, 0xeaa127fa);
	HH4<s33>(c, d, a, b, x3, 0xd4ef3085);
	HH4<s34>(b, c, d, a, x6, 0x4881d05);
	HH4<s31>(a, b, c, d, x9, 0xd9d4d039);
	HH4<s32>(d, a, b, c, x12, 0xe6db99e5);
	HH4<s33>(c, d, a, b, x15, 0x1fa27cf8);
	HH4<s34>(b, c, d, a, x2, 0xc4ac5665);

	II4<s41>(a, b, c, d, x0, 0xf4292244);
	II4<s42>(d, a, b, c, x7, 0x432aff97);
	II4<s43>(c, d, a, b, x14, 0xab9423a7);
	II4<s44>(b, c, d, a, x5, 0xfc93a039);
	II4<s41>(a, b, c, d, x12, 0x655b59c3);
	II4<s42>(d, a, b, c, x3, 0x8f0ccc92);
	II4<s43>(c, d, a, b, x10, 0xffeff47d);
	II4<s44>(b, c, d, a, x1, 0x85845dd1);
	II4<s41>(a, b, c, d, x8, 0x6fa87e4f);
	II4<s42>(d, a, b, c, x15, 0xfe2ce6e0);
	II4<s43>(c, d, a, b, x6, 0xa3014314);
	II4<s44>(b, c, d, a, x13, 0x4e0811a1);
	II4<s41>(a, b, c, d, x4, 0xf7537e82);
	II4<s42>(d, a, b, c, x11, 0xbd3af235);
	II4<s43>(c, d, a, b, x2, 0x2ad7d2bb);
	II4<s44>(b, c, d, a, x9, 0xeb86d391);

	a = vaddq_u32(a, a0);
	b = vaddq_u32(b, b0);
	c = vaddq_u32(c, c0);
	d = vaddq_u32(d, d0);

	if (states != nullptr)
	{
		uint32_t av[4], bv[4], cv[4], dv[4];
		vst1q_u32(av, a);
		vst1q_u32(bv, b);
		vst1q_u32(cv, c);
		vst1q_u32(dv, d);
		for (int lane = 0; lane < 4; ++lane)
		{
			states[lane][0] = SwapEndian32(av[lane]);
			states[lane][1] = SwapEndian32(bv[lane]);
			states[lane][2] = SwapEndian32(cv[lane]);
			states[lane][3] = SwapEndian32(dv[lane]);
		}
	}
	else
	{
		uint32x4_t mix = veorq_u32(veorq_u32(a, b), veorq_u32(c, d));
#if defined(__aarch64__)
		md5_discard_sink ^= vaddvq_u32(mix);
#else
		uint32_t reduced[4];
		vst1q_u32(reduced, mix);
		md5_discard_sink ^= reduced[0] ^ reduced[1] ^ reduced[2] ^ reduced[3];
#endif
	}
}
#endif

/**
 * StringProcess: 将单个输入字符串转换成MD5计算所需的消息数组
 * @param input 输入
 * @param[out] n_byte 用于给调用者传递额外的返回值，即最终Byte数组的长度
 * @return Byte消息数组
 */
Byte *StringProcess(string input, int *n_byte)
{
	// 将输入的字符串转换为Byte为单位的数组
	Byte *blocks = (Byte *)input.c_str();
	int length = input.length();

	// 计算原始消息长度（以比特为单位）
	int bitLength = length * 8;

	// paddingBits: 原始消息需要的padding长度（以bit为单位）
	// 对于给定的消息，将其补齐至length%512==448为止
	// 需要注意的是，即便给定的消息满足length%512==448，也需要再pad 512bits
	int paddingBits = bitLength % 512;
	if (paddingBits > 448)
	{
		paddingBits = 512 - (paddingBits - 448);
	}
	else if (paddingBits < 448)
	{
		paddingBits = 448 - paddingBits;
	}
	else if (paddingBits == 448)
	{
		paddingBits = 512;
	}

	// 原始消息需要的padding长度（以Byte为单位）
	int paddingBytes = paddingBits / 8;
	// 创建最终的字节数组
	// length + paddingBytes + 8:
	// 1. length为原始消息的长度（bits）
	// 2. paddingBytes为原始消息需要的padding长度（Bytes）
	// 3. 在pad到length%512==448之后，需要额外附加64bits的原始消息长度，即8个bytes
	int paddedLength = length + paddingBytes + 8;
	Byte *paddedMessage = new Byte[paddedLength];

	// 复制原始消息
	memcpy(paddedMessage, blocks, length);

	// 添加填充字节。填充时，第一位为1，后面的所有位均为0。
	// 所以第一个byte是0x80
	paddedMessage[length] = 0x80;							 // 添加一个0x80字节
	memset(paddedMessage + length + 1, 0, paddingBytes - 1); // 填充0字节

	// 添加消息长度（64比特，小端格式）
	for (int i = 0; i < 8; ++i)
	{
		// 特别注意此处应当将bitLength转换为uint64_t
		// 这里的length是原始消息的长度
		paddedMessage[length + paddingBytes + i] = ((uint64_t)length * 8 >> (i * 8)) & 0xFF;
	}

	// 验证长度是否满足要求。此时长度应当是512bit的倍数
	int residual = 8 * paddedLength % 512;
	// assert(residual == 0);

	// 在填充+添加长度之后，消息被分为n_blocks个512bit的部分
	*n_byte = paddedLength;
	return paddedMessage;
}


/**
 * MD5Hash: 将单个输入字符串转换成MD5
 * @param input 输入
 * @param[out] state 用于给调用者传递额外的返回值，即最终的缓冲区，也就是MD5的结果
 * @return Byte消息数组
 */
void MD5Hash(string input, bit32 *state)
{

	Byte *paddedMessage;
	int *messageLength = new int[1];
	for (int i = 0; i < 1; i += 1)
	{
		paddedMessage = StringProcess(input, &messageLength[i]);
		// cout<<messageLength[i]<<endl;
		assert(messageLength[i] == messageLength[0]);
	}
	int n_blocks = messageLength[0] / 64;

	// bit32* state= new bit32[4];
	state[0] = 0x67452301;
	state[1] = 0xefcdab89;
	state[2] = 0x98badcfe;
	state[3] = 0x10325476;

	// 逐block地更新state
	for (int i = 0; i < n_blocks; i += 1)
	{
		bit32 x[16];

		// 下面的处理，在理解上较为复杂
		for (int i1 = 0; i1 < 16; ++i1)
		{
			x[i1] = (paddedMessage[4 * i1 + i * 64]) |
					(paddedMessage[4 * i1 + 1 + i * 64] << 8) |
					(paddedMessage[4 * i1 + 2 + i * 64] << 16) |
					(paddedMessage[4 * i1 + 3 + i * 64] << 24);
		}

		bit32 a = state[0], b = state[1], c = state[2], d = state[3];

		auto start = system_clock::now();
		/* Round 1 */
		FF(a, b, c, d, x[0], s11, 0xd76aa478);
		FF(d, a, b, c, x[1], s12, 0xe8c7b756);
		FF(c, d, a, b, x[2], s13, 0x242070db);
		FF(b, c, d, a, x[3], s14, 0xc1bdceee);
		FF(a, b, c, d, x[4], s11, 0xf57c0faf);
		FF(d, a, b, c, x[5], s12, 0x4787c62a);
		FF(c, d, a, b, x[6], s13, 0xa8304613);
		FF(b, c, d, a, x[7], s14, 0xfd469501);
		FF(a, b, c, d, x[8], s11, 0x698098d8);
		FF(d, a, b, c, x[9], s12, 0x8b44f7af);
		FF(c, d, a, b, x[10], s13, 0xffff5bb1);
		FF(b, c, d, a, x[11], s14, 0x895cd7be);
		FF(a, b, c, d, x[12], s11, 0x6b901122);
		FF(d, a, b, c, x[13], s12, 0xfd987193);
		FF(c, d, a, b, x[14], s13, 0xa679438e);
		FF(b, c, d, a, x[15], s14, 0x49b40821);

		/* Round 2 */
		GG(a, b, c, d, x[1], s21, 0xf61e2562);
		GG(d, a, b, c, x[6], s22, 0xc040b340);
		GG(c, d, a, b, x[11], s23, 0x265e5a51);
		GG(b, c, d, a, x[0], s24, 0xe9b6c7aa);
		GG(a, b, c, d, x[5], s21, 0xd62f105d);
		GG(d, a, b, c, x[10], s22, 0x2441453);
		GG(c, d, a, b, x[15], s23, 0xd8a1e681);
		GG(b, c, d, a, x[4], s24, 0xe7d3fbc8);
		GG(a, b, c, d, x[9], s21, 0x21e1cde6);
		GG(d, a, b, c, x[14], s22, 0xc33707d6);
		GG(c, d, a, b, x[3], s23, 0xf4d50d87);
		GG(b, c, d, a, x[8], s24, 0x455a14ed);
		GG(a, b, c, d, x[13], s21, 0xa9e3e905);
		GG(d, a, b, c, x[2], s22, 0xfcefa3f8);
		GG(c, d, a, b, x[7], s23, 0x676f02d9);
		GG(b, c, d, a, x[12], s24, 0x8d2a4c8a);

		/* Round 3 */
		HH(a, b, c, d, x[5], s31, 0xfffa3942);
		HH(d, a, b, c, x[8], s32, 0x8771f681);
		HH(c, d, a, b, x[11], s33, 0x6d9d6122);
		HH(b, c, d, a, x[14], s34, 0xfde5380c);
		HH(a, b, c, d, x[1], s31, 0xa4beea44);
		HH(d, a, b, c, x[4], s32, 0x4bdecfa9);
		HH(c, d, a, b, x[7], s33, 0xf6bb4b60);
		HH(b, c, d, a, x[10], s34, 0xbebfbc70);
		HH(a, b, c, d, x[13], s31, 0x289b7ec6);
		HH(d, a, b, c, x[0], s32, 0xeaa127fa);
		HH(c, d, a, b, x[3], s33, 0xd4ef3085);
		HH(b, c, d, a, x[6], s34, 0x4881d05);
		HH(a, b, c, d, x[9], s31, 0xd9d4d039);
		HH(d, a, b, c, x[12], s32, 0xe6db99e5);
		HH(c, d, a, b, x[15], s33, 0x1fa27cf8);
		HH(b, c, d, a, x[2], s34, 0xc4ac5665);

		/* Round 4 */
		II(a, b, c, d, x[0], s41, 0xf4292244);
		II(d, a, b, c, x[7], s42, 0x432aff97);
		II(c, d, a, b, x[14], s43, 0xab9423a7);
		II(b, c, d, a, x[5], s44, 0xfc93a039);
		II(a, b, c, d, x[12], s41, 0x655b59c3);
		II(d, a, b, c, x[3], s42, 0x8f0ccc92);
		II(c, d, a, b, x[10], s43, 0xffeff47d);
		II(b, c, d, a, x[1], s44, 0x85845dd1);
		II(a, b, c, d, x[8], s41, 0x6fa87e4f);
		II(d, a, b, c, x[15], s42, 0xfe2ce6e0);
		II(c, d, a, b, x[6], s43, 0xa3014314);
		II(b, c, d, a, x[13], s44, 0x4e0811a1);
		II(a, b, c, d, x[4], s41, 0xf7537e82);
		II(d, a, b, c, x[11], s42, 0xbd3af235);
		II(c, d, a, b, x[2], s43, 0x2ad7d2bb);
		II(b, c, d, a, x[9], s44, 0xeb86d391);

		state[0] += a;
		state[1] += b;
		state[2] += c;
		state[3] += d;
	}

	// 下面的处理，在理解上较为复杂
	for (int i = 0; i < 4; i++)
	{
		uint32_t value = state[i];
		state[i] = SwapEndian32(value);
	}

	// 输出最终的hash结果
	// for (int i1 = 0; i1 < 4; i1 += 1)
	// {
	// 	cout << std::setw(8) << std::setfill('0') << hex << state[i1];
	// }
	// cout << endl;

	// 释放动态分配的内存
	// 实现SIMD并行算法的时候，也请记得及时回收内存！
	delete[] paddedMessage;
	delete[] messageLength;
}

void MD5HashBatch(const vector<string> &inputs, vector<array<bit32, 4>> &states)
{
	states.resize(inputs.size());

	size_t i = 0;
#if defined(MD5_HAS_NEON)
	while (i + 4 <= inputs.size())
	{
		if (inputs[i].size() <= 55 &&
			inputs[i + 1].size() <= 55 &&
			inputs[i + 2].size() <= 55 &&
			inputs[i + 3].size() <= 55)
		{
			MD5Hash4Short(&inputs[i], &states[i]);
			i += 4;
		}
		else
		{
			MD5Hash(inputs[i], states[i].data());
			++i;
		}
	}
#endif
	for (; i < inputs.size(); ++i)
	{
		MD5Hash(inputs[i], states[i].data());
	}
}

void MD5HashBatchDiscard(const vector<string> &inputs)
{
	size_t i = 0;
#if defined(MD5_HAS_NEON)
	while (i + 4 <= inputs.size())
	{
		if (inputs[i].size() <= 55 &&
			inputs[i + 1].size() <= 55 &&
			inputs[i + 2].size() <= 55 &&
			inputs[i + 3].size() <= 55)
		{
			MD5Hash4Short(&inputs[i], nullptr);
			i += 4;
		}
		else
		{
			bit32 state[4];
			MD5Hash(inputs[i], state);
			md5_discard_sink ^= state[0] ^ state[1] ^ state[2] ^ state[3];
			++i;
		}
	}
#endif
	for (; i < inputs.size(); ++i)
	{
		bit32 state[4];
		MD5Hash(inputs[i], state);
#if defined(MD5_HAS_NEON)
		md5_discard_sink ^= state[0] ^ state[1] ^ state[2] ^ state[3];
#endif
	}
}

