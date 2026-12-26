#!/usr/bin/env python3

import sys

import matplotlib.pyplot as plt
import numpy as np
import pandas as pd
from pathlib import Path

csv_file = Path(sys.argv[1]) if len(sys.argv) > 1 else \
    Path(__file__).parent.parent / 'build' / 'benchmarks' / 'fragmentation_results.csv'
if not csv_file.exists():
    sys.exit(f'{csv_file} not found: run fragmentation_benchmark first or pass the path of its CSV file')

df = pd.read_csv(csv_file)
strategy_stats = df.groupby('Strategy')['OverheadPercent'].agg(['mean', 'std']).reset_index()
strategies = strategy_stats['Strategy'].tolist()
avg_overhead = strategy_stats['mean'].tolist()
std_overhead = strategy_stats['std'].tolist()

block_stats = df.groupby('BlockSize')['OverheadPercent'].agg(['mean', 'std']).reset_index()
block_sizes = [f"{int(bs)}B" if bs < 1024 else f"{int(bs//1024)}KB" for bs in block_stats['BlockSize']]
block_overhead = block_stats['mean'].tolist()
block_std = block_stats['std'].tolist()

plt.rcParams['font.family'] = 'DejaVu Sans'

# Create single figure with two key plots
fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(14, 5))

# Plot 1: Strategy comparison (with error bars for scientific accuracy)
x = np.arange(len(strategies))
colors = ['#2E86AB' if s == 'BEST_FIT' else '#F18F01' for s in strategies]

bars1 = ax1.bar(x, avg_overhead, yerr=std_overhead, color=colors, alpha=0.8, width=0.6,
                capsize=5, error_kw={'linewidth': 2, 'ecolor': 'black', 'alpha': 0.6})

ax1.set_xlabel('Стратегия аллокации', fontsize=12, fontweight='bold')
ax1.set_ylabel('Средний Overhead (%)', fontsize=12, fontweight='bold')
ax1.set_title('Сравнение стратегий аллокации\n(меньше = лучше)', fontsize=13, fontweight='bold')
ax1.set_xticks(x)
ax1.set_xticklabels(strategies, rotation=0, fontsize=10)
ax1.grid(axis='y', alpha=0.3, linestyle='--')

# Auto-adjust ylim to fit error bars comfortably
max_with_error = max([avg_overhead[i] + std_overhead[i] for i in range(len(avg_overhead))])
ax1.set_ylim(0, max_with_error * 1.2)  # 20% headroom for labels

# Add value labels
for i, (bar, val) in enumerate(zip(bars1, avg_overhead)):
    ax1.text(bar.get_x() + bar.get_width()/2., val + std_overhead[i] + 0.8,
             f'{val:.1f}%',
             ha='center', va='bottom', fontsize=10, fontweight='bold')

# Highlight best strategy
best_idx = avg_overhead.index(min(avg_overhead))
ax1.text(best_idx, avg_overhead[best_idx] - 1.5, 'Оптимально',
         ha='center', fontsize=9, fontweight='bold', color='white',
         bbox=dict(boxstyle='round,pad=0.3', facecolor='#06A77D', alpha=0.8))

# Plot 2: Block size impact (with error bars)
x2 = np.arange(len(block_sizes))
colors2 = ['#06A77D' if overhead == min(block_overhead) else '#F18F01' for overhead in block_overhead]

bars2 = ax2.bar(x2, block_overhead, yerr=block_std, color=colors2, alpha=0.8, width=0.6,
                capsize=5, error_kw={'linewidth': 2, 'ecolor': 'black', 'alpha': 0.6})

ax2.set_xlabel('Размер блока', fontsize=12, fontweight='bold')
ax2.set_ylabel('Средний Overhead (%)', fontsize=12, fontweight='bold')
ax2.set_title('Влияние размера блока\n(меньше = лучше)', fontsize=13, fontweight='bold')
ax2.set_xticks(x2)
ax2.set_xticklabels(block_sizes, fontsize=10)
ax2.grid(axis='y', alpha=0.3, linestyle='--')

# Auto-adjust ylim to fit error bars
max_with_error2 = max([block_overhead[i] + block_std[i] for i in range(len(block_overhead))])
ax2.set_ylim(0, max_with_error2 * 1.2)

for bar, val, std in zip(bars2, block_overhead, block_std):
    ax2.text(bar.get_x() + bar.get_width()/2., val + std + 0.8,
             f'{val:.1f}%',
             ha='center', va='bottom', fontsize=10, fontweight='bold')

optimal_level = min(block_overhead)
ax2.axhline(y=optimal_level, color='#06A77D', linestyle='--', linewidth=2.5, alpha=0.8,
            label=f'Оптимальный уровень (~{optimal_level:.1f}%)')
ax2.legend(fontsize=9, loc='upper right')

plt.tight_layout()
plt.savefig('fragmentation_simple.png', dpi=300, bbox_inches='tight')
