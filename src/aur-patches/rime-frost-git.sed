# Give short spoken phrases (shi ma, shi de, ke yi de...) their place in
# rime-frost. Its words are counted with a segmenter that cuts a closing
# particle off, so these are missing or have the weight 0, and a rare word of the
# same reading comes first; librime then makes no sentence of the reading
# either. Here are replies, phrases with a closing particle, and a few common
# words, that rime-ice puts first for their reading with about ten times the
# weight rime-frost gives the word it offers. The weights are a tenth of
# rime-ice's, which is rime-frost's scale; only the adjectives of common adverbs
# (tu ran de) come after those. One that the upstream tables give a weight is
# left alone: drop this patch once that is all of them.
/^build() {$/,/^}$/{
/^  cd "\${_pkgbase}" || return$/a\
  {\
    printf '%s\\n' --- 'name: replies' 'version: "1"' 'sort: by_weight' ...\
    awk -F'\\t' 'NR == FNR { line[$1, $2] = $0; word[++n] = $1 SUBSEP $2; next }\
      $3 + 0 > 0 { delete line[$1, $2] }\
      END { for (i = 1; i <= n; i++) if (word[i] in line) print line[word[i]] }' - \\\
      $(sed -n 's|^ *- \\(cn_dicts[^ ]*\\).*|\\1.dict.yaml|p' rime_frost.dict.yaml)\
  } >cn_dicts/replies.dict.yaml <<'WORDS' || return\
时间的	shi jian de	46671\
是的	shi de	35000\
等的	deng de	34004\
发现的	fa xian de	21685\
会的	hui de	20000\
可能的	ke neng de	17328\
最后登录	zui hou deng lu	14057\
任何的	ren he de	10937\
是吗	shi ma	10839\
要的	yao de	10000\
这的	zhe de	9999\
对的	dui de	9735\
中和	zhong he	9000\
有我	you wo	8341\
给的	gei de	7380\
禁止的	jin zhi de	6377\
全的	quan de	5804\
没有的	mei you de	5518\
想的	xiang de	5000\
可以的	ke yi de	4756\
来吗	lai ma	4399\
可以了	ke yi le	3954\
不知道的	bu zhi dao de	3014\
不会的	bu hui de	2986\
去吗	qu ma	2938\
可惜的	ke xi de	2856\
回去的	hui qu de	2810\
真是的	zhen shi de	2289\
要吗	yao ma	1810\
在吗	zai ma	1758\
会吗	hui ma	1567\
在的	zai de	1500\
优势的	you shi de	1500\
没有来	mei you lai	1454\
要啊	yao a	1373\
行政监察	xing zheng jian cha	1234\
挤出机	ji chu ji	1179\
会啊	hui a	1158\
能吗	neng ma	1146\
一些个	yi xie ge	1121\
是呢	shi ne	1085\
链接速度	lian jie su du	1085\
没有呢	mei you ne	1082\
怎么的	zen me de	999\
不是的	bu shi de	953\
还没呢	hai mei ne	925\
可以吧	ke yi ba	876\
有吧	you ba	818\
能的	neng de	800\
给呀	gei ya	777\
见吗	jian ma	730\
想吗	xiang ma	666\
硬吗	ying ma	666\
容易的	rong yi de	625\
真的啊	zhen de a	606\
就是啊	jiu shi a	592\
不可以的	bu ke yi de	591\
不嘛	bu ma	588\
不知道了	bu zhi dao le	587\
不能的	bu neng de	555\
渴吗	ke ma	555\
早吗	zao ma	555\
懂吧	dong ba	555\
一倍了	yi bei le	555\
还有呢	hai you ne	552\
能啊	neng a	542\
一起吧	yi qi ba	536\
打不通了	da bu tong le	532\
需要吗	xu yao ma	467\
没办法的	mei ban fa de	466\
主动的	zhu dong de	460\
会呀	hui ya	417\
不会了	bu hui le	412\
继续了	ji xu le	395\
不是了	bu shi le	347\
没有吗	mei you ma	333\
那得了	na de le	333\
睡吗	shui ma	333\
带吧	dai ba	333\
同意吗	tong yi ma	333\
到底儿了	dao di er le	333\
你的吗	ni de ma	333\
一个吗	yi ge ma	333\
是不是啊	shi bu shi a	332\
可能吧	ke neng ba	330\
还好了	hai hao le	320\
不要紧的	bu yao jin de	315\
逐渐的	zhu jian de	310\
是了	shi le	300\
有我们	you wo men	200\
那个啊	na ge a	188\
两个吧	liang ge ba	111\
突然的	tu ran de	90\
经常的	jing chang de	40\
勉强的	mian qiang de	40\
不高兴的	bu gao xing de	10\
WORDS\
  sed -i 's|^import_tables:.*|&\\n  - cn_dicts/replies|' rime_frost.dict.yaml
}
