/* SPDX-License-Identifier: GPL-2.0-only */
static int pmu_delta(const unsigned long long before[3],const unsigned long long after[3],
                     unsigned long long delta[3],unsigned long long *khz)
{
    for(int i=0;i<3;i++){
        if(after[i]<before[i])return -1;
        delta[i]=after[i]-before[i];
    }
    if(!delta[0] || !delta[2] || delta[1]!=delta[2] || delta[0]>~0ULL/1000000ULL)return -1;
    *khz=delta[0]*1000000ULL/delta[2];
    return 0;
}
