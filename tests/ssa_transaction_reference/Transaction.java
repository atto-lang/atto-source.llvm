import java.nio.file.*;
public class Transaction {
 static int run(long a,long b,long c,long[] out,int mutation){
  long x;
  try{x=Math.multiplyExact(a,b);}catch(ArithmeticException e){return 0;}
  if(mutation==1)out[1]=x;
  if(c==0||(x==Long.MIN_VALUE&&c==-1)){if(mutation==2)out[2]=0;return 0;}
  long y=x/c;out[1]=x;out[2]=y;return 1;
 }
 public static void main(String[] args)throws Exception{
  int[] bad=new int[3];int total=0;
  for(String line:Files.readAllLines(Path.of(args[0]))){String[] f=line.split(" ");long a=Long.parseLong(f[0]),b=Long.parseLong(f[1]),c=Long.parseLong(f[2]),old0=Long.parseLong(f[3]),old1=Long.parseLong(f[4]),x=Long.parseLong(f[6]),y=Long.parseLong(f[7]);int ok=Integer.parseInt(f[5]);
   for(int m=0;m<3;m++){long[] out={0x1122334455667788L,old0,old1,-0x1122334455667788L};int s=run(a,b,c,out,m);if(s!=ok||out[0]!=0x1122334455667788L||out[1]!=x||out[2]!=y||out[3]!=-0x1122334455667788L)bad[m]++;}total++;
  }System.out.printf("%d %d %d %d%n",total,bad[0],bad[1],bad[2]);
 }
}
