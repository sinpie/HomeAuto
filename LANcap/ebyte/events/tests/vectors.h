/* Generated once from the Perl daemon's own formulas (Digest::SHA) for a fixed key 00..1f, nl 11*8, np 22*8:
 * E lines for seq 1 "PING" and seq 2 "ST|elev|" + 300 x; the OK tag mac16(key, "L|" np nl); a video record
 * seq 7 of bytes 0..99; a pad frame C|3 of "CALL|D". */
static const char SEAL1[] = "E|1|053289de|eb7c2e4c47b21f493f75632f6e90f32b";
static const char SEAL2[] = "E|2|8a1437ca1e989d30ed8d88ecc071c5467735197e072ed4f9e0a0408d4cba25b99f218b66ce9da8eefed4800dcb5426e20dff523587e77455b4e28a9e5e325f5fadad9f27dd266cbc4e4bdd9659c778768b41361c95c18fa03ee7f354f0ded4697c1c44bec4bd6bb1b5c20d1a65e0b0dbcb929ce481dd5697faaee01e04e65c3f01a0c7b462b21dd9c1077dc81ff44fe184468fae51e7e6bd06e876b1b6463784ddcec090c6428fd531302c18a30125bf65ee67c38d61ecbf9b0ec9e8746e7f60b4250cb7bb4e3d23f1d8e3eef8e29663b7cc743227a551e8693ca384c3af591ae959301b23669e96405b59fc46cba19161aedafab82fd968c0c72736a6e93e3ec1de2ab82d45ed3390ba510cc1b44f4858cab4d2d22c41fbe2959872f816ecb1969dd868f3b35c37a1f033a55a36ce63f0c337bc|f279b267b896b445435a12eb8a22d238";
static const char OKTAG[] = "990d3bc6cdfaf953a544a1113ace0c05";
static const char VIDREC[] = "00000078000000077421411e75b542a1c0f42f8fc9a9b4b7c71b352205c4bad098e5f9f315785b961c9931a9807d5e6302816efd0a1f6a3e929df3400d7843ae7d5e9477cb0b3b7c0b020bb582adda197ed81d8cf23b7ff86fd10a0eeb3708ea4213f03e887e528e73dd94b0ca89c513e73b08f5ae27e3ae535cdbf5";
static const char PADC[] = "C|3|c0f89da7c211|85a15e63daf2ac73f33a6e077148f43c";
