# Copyright (c) 2007 The Hewlett-Packard Development Company
# All rights reserved.
#
# The license below extends only to copyright in the software and shall
# not be construed as granting a license to any other intellectual
# property including but not limited to intellectual property relating
# to a hardware implementation of the functionality of the software
# licensed hereunder.  You may use the software subject to the license
# terms below provided that you ensure that this notice is replicated
# unmodified and in its entirety in all distributions of the software,
# modified or unmodified, in source code or in binary form.
#
# Redistribution and use in source and binary forms, with or without
# modification, are permitted provided that the following conditions are
# met: redistributions of source code must retain the above copyright
# notice, this list of conditions and the following disclaimer;
# redistributions in binary form must reproduce the above copyright
# notice, this list of conditions and the following disclaimer in the
# documentation and/or other materials provided with the distribution;
# neither the name of the copyright holders nor the names of its
# contributors may be used to endorse or promote products derived from
# this software without specific prior written permission.
#
# THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
# "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
# LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
# A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
# OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
# SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
# LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
# DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
# THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
# (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
# OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

microcode = """
def macroop BSWAP_W_R
{
    # The SDM leaves the 16-bit result undefined. Select zero for the word.
    xor reg, reg, reg, dataSize=2
};

def macroop BSWAP_D_R
{
    bswapvalue reg, reg, dataSize=4
};

def macroop BSWAP_Q_R
{
    bswaplow t1, reg, dataSize=8
    bswapjoin reg, reg, t1, dataSize=8
};
"""

for form, address, prefix in (("M", "sib", ""), ("P", "riprel", "rdip t7\n")):
    microcode += f"""
def macroop MOVBE_R_{form} {{
    {prefix}ld t1, seg, {address}, disp
    movbevalue reg, t1
}};
def macroop MOVBE_{form}_R {{
    {prefix}movbevalue t1, reg
    st t1, seg, {address}, disp
}};
"""
for name, width in (("CRC32_B", "1"), ("CRC32", "env.dataSize")):
    microcode += f"""
def macroop {name}_R_R {{
    crc32value reg, reg, regm, dataSize="{width}"
}};
def macroop {name}_R_M {{
    ld t1, seg, sib, disp, dataSize="{width}"
    crc32value reg, reg, t1, dataSize="{width}"
}};
def macroop {name}_R_P {{
    ldrip t1, seg, riprel, disp, dataSize="{width}"
    crc32value reg, reg, t1, dataSize="{width}"
}};
"""
