/*********************************************************************************************************\
|*                                                                                                        *|
|* SPDX-FileCopyrightText: Copyright (c) 2019-2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.  *|
|* SPDX-License-Identifier: MIT                                                                           *|
|*                                                                                                        *|
|* Permission is hereby granted, free of charge, to any person obtaining a                                *|
|* copy of this software and associated documentation files (the "Software"),                             *|
|* to deal in the Software without restriction, including without limitation                              *|
|* the rights to use, copy, modify, merge, publish, distribute, sublicense,                               *|
|* and/or sell copies of the Software, and to permit persons to whom the                                  *|
|* Software is furnished to do so, subject to the following conditions:                                   *|
|*                                                                                                        *|
|* The above copyright notice and this permission notice shall be included in                             *|
|* all copies or substantial portions of the Software.                                                    *|
|*                                                                                                        *|
|* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR                             *|
|* IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,                               *|
|* FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL                               *|
|* THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER                             *|
|* LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING                                *|
|* FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER                                    *|
|* DEALINGS IN THE SOFTWARE.                                                                              *|
|*                                                                                                        *|
|*                                                                                                        *|
\*********************************************************************************************************/
// Minimal SM5 encoding adapted from NVIDIA/nvapi nvHLSLExtnsInternal.h.
// u7 is reserved only during shader creation. Leave it unbound at dispatch.
// The driver recognizes these counter/store sequences, including the dummy
// store that names the real UAV. uint2 is ordered (low word, high word).
struct NvInstruction
{
    uint opcode, rid, sid;
    uint4 dst1, src3, src4, src5;
    uint4 src0, src1, src2, dst0;
    uint markUavRef, numOutputs;
    float padding[27];
};
RWStructuredBuffer<NvInstruction> NvExt : register(u7);

uint NvReference(RWByteAddressBuffer target)
{
    uint ref = NvExt.IncrementCounter();
    NvExt[ref].markUavRef = 1;
    target.Store(ref, 0);
    return NvExt.IncrementCounter();
}

uint2 NvInterlockedMaxUint64(RWByteAddressBuffer target, uint address, uint2 value)
{
    uint op = NvReference(target);
    NvExt[op].src0.x = address;
    NvExt[op].src1.xy = value;
    NvExt[op].src2.x = 6; // MAX
    NvExt[op].opcode = 20; // NV_EXTN_OP_UINT64_ATOMIC
    return NvExt[op].dst0.xy;
}

uint2 NvCompareExchangeUint64(RWByteAddressBuffer target, uint address, uint2 expected, uint2 value)
{
    uint op = NvReference(target);
    NvExt[op].src0.x = address;
    NvExt[op].src1.xy = expected;
    NvExt[op].src1.zw = value;
    NvExt[op].src2.x = 9; // CAS
    NvExt[op].opcode = 20;
    return NvExt[op].dst0.xy;
}
