const fs=require('fs'),https=require('https');
https.get('https://raw.githubusercontent.com/torvalds/linux/master/drivers/net/wireless/marvell/mwifiex/cfg80211.c',{headers:{'user-agent':'r'}},r=>{const b=[];r.on('data',c=>b.push(c));r.on('end',()=>{fs.writeFileSync('_src/cfg80211.c',Buffer.concat(b));console.log(Buffer.concat(b).length);});});
